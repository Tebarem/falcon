// Host-side orchestration for Box3D's deterministic GPU physics solver:
// - Compact 16B-aligned structs & split hot/cold ShapeGeom (with analytical SHAPE_BOX = 6) + ShapeMat
// - Active-only freezing & persistent Frozen Spatial Grid (rebuilt only when CTR_FROZEN_CHANGED > 0)
// - Deterministic Blelloch-scanned active compaction & 4-pass 8-bit Morton radix sort (TILE_SIZE = 64)
// - Fused 14-cell half-neighborhood broad-phase + analytical narrow-phase + 32B ping-pong warm cache
// - Deterministic Tile-LDS TGS-Soft (4 substeps in 2 launches) + mass-split fixed-point boundary Jacobi
// - Zero global graph coloring, zero pairTable, zero hullData fetches for boxes!

#include "gpu_device.h"
#include "gpu_world.h"

#include "body.h"
#include "broad_phase.h"
#include "constraint_graph.h"
#include "contact.h"
#include "contact_solver.h"
#include "core.h"
#include "dynamic_tree.h"
#include "island.h"
#include "parallel_for.h"
#include "physics_world.h"
#include "platform.h"
#include "shape.h"
#include "solver.h"
#include "solver_set.h"
#include "table.h"

#include "box3d/collision.h"
#include "box3d/constants.h"

#include <float.h>
#if defined( _M_X64 ) || defined( __x86_64__ )
#include <immintrin.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined( BOX3D_DOUBLE_PRECISION )
#error "The GPU step has single precision positions"
#endif

float b3DefaultFrictionCallback( float frictionA, uint64_t materialA, float frictionB, uint64_t materialB );
float b3DefaultRestitutionCallback( float restitutionA, uint64_t materialA, float restitutionB, uint64_t materialB );

#define GPU_BODY_STATIC ( 1u << 31 )
#define GPU_BODY_ASLEEP ( 1u << 30 )
#define GPU_BODY_ASLEEP_DYNAMIC ( 1u << 29 )
#define GPU_BODY_AWAKE ( 1u << 28 )
#define GPU_BODY_ON_CPU ( 1u << 27 )
#define POSE_IS_NEWS B3_GPU_POSE_IS_NEWS

#define SHAPE_CAPSULE 0u
#define SHAPE_HULL 3u
#define SHAPE_SPHERE 5u
#define SHAPE_BOX 6u

#define NO_SHAPE 0xFFFFFFFFu
#define TILE_SIZE 64u
#define K_LDS_CONTACTS 512u
#define BND_COLOR_COUNT 20u
#define BND_COLOR_ROUNDS 12u
#define MOST_HITS 4096u
#define MOST_MOTIONS 1024u
#define MOST_WAKES 1024u
#define FAST_FETCHED 1024
#define LEAST_STEPS_BETWEEN_RESTS 120u
#define MOST_STEPS_BETWEEN_RESTS 3600u
#define STEPS_ON_CPU 300u
#define SHAPE_WOKE 0x80u
#define CONTACTS_PER_BODY 8
#define HULL_BYTES 960

enum { SHAPE_CAN_RECYCLE = 1, SHAPE_HIT_EVENTS = 2, SHAPE_LARGE_FACES = 4, SHAPE_NO_PAIRS = 8, SHAPE_BOUNDED = 16 };
enum { RULE_SLEEP = 1, RULE_CONTINUOUS = 2, RULE_FREEZE = 4, RULE_THAW_ALL = 8 };
enum { WORLD_HAS_STATIC = 1, WORLD_HAS_FROZEN = 2 };

enum
{
    CTR_ACTIVE = 0,
    CTR_TILES,
    CTR_CONSTRAINTS,
    CTR_INTRA_RAW,
    CTR_BOUNDARY,
    CTR_HULL_QUEUE,
    CTR_BOUNCY,
    CTR_LARGE,
    CTR_HITS,
    CTR_RESTITUTION,
    CTR_MOTIONS,
    CTR_WAKES,
    CTR_DROPPED,
    CTR_FROZEN,
    CTR_FROZEN_CHANGED,
    CTR_RESTING,
    CTR_MOVING,
    CTR_FAST,
    CTR_RESTFUL,
    CTR_FAST_BODIES,
    CTR_FAST_SHAPES,
    CTR_SWEPT,
    CTR_FELL,
    CTR_WET,
    CTR_WARM_USED,
    CTR_SOLVED,
    CTR_ROUND_QUEUE,
    CTR_BOX_QUEUE,
    CTR_WARM_WRITTEN,
    CTR_SIZES = 32,
    CTR_BND_COLOR_SIZE = 288,
    CTR_BND_COLOR_START = 309,
    CTR_BND_COLOR_CURSOR = 330,
    COUNTER_COUNT = 384,
};

enum
{
    ARGS_ACTIVE = 0,
    ARGS_TILES,
    ARGS_HULL_QUEUE,
    ARGS_BOUNDARY,
    ARGS_BOUNCY,
    ARGS_INTRA_RAW,
    ARGS_CONSTRAINTS,
    ARGS_FAST_BODIES,
    ARGS_FAST_SHAPES,
    ARGS_LARGE,
    ARGS_ROUND_QUEUE,
    ARGS_BOX_QUEUE,
    ARGS_WARM_CLEAR,
    ARGS_FROZEN_CELLS,
    ARGS_FROZEN_SHAPES,
    ARGS_FROZEN_BROAD,
    ARGS_BND_COLOR = 16,
    ARGS_COUNT = 37,
};

// --- Host mirrors of physics_types.slang structs (exact byte layout) ---

typedef struct GpuBodyProps
{
    b3Vec3 localCenter;
    float invMass;
    b3Vec3 maxExtent;
    float linearDamping;
    float invInertia[6];
    float angularDamping, gravityScale;
    float inertia[6];
    float sleepSpeed, fastMotion;
    b3Vec3 force;
    uint32_t id;
    b3Vec3 torque;
    uint32_t headShape;
    float still[8];
} GpuBodyProps;

typedef struct GpuBodyPose
{
    b3Quat q;
    b3Vec3 center;
    uint32_t id;
    b3Vec3 v;
    uint32_t flags;
    b3Vec3 w;
    float sleepTime;
} GpuBodyPose;

typedef struct GpuFastBody
{
    b3BodyState state;
    uint32_t id, pad[3];
} GpuFastBody;

typedef struct GpuShapeGeom
{
    float p0[4];
    float p1[4];  // p1[3] = nextShape (asuint)
    float q[4];
    uint32_t meta[4];  // body, type, flags, hullOffset
} GpuShapeGeom;

typedef struct GpuShapeMat
{
    float friction, restitution, rollingResistance, rollingRadius;
    b3Vec3 tangentVelocity;
    float fastMotion;
    uint64_t category, mask;
    int32_t group;
    uint32_t born, changed;
    float margin;
} GpuShapeMat;

typedef struct GpuShapeUpload
{
    GpuShapeGeom geom;
    GpuShapeMat mat;
    uint32_t id, pad[3];
} GpuShapeUpload;

typedef struct GpuAabb
{
    b3Vec3 lower;
    uint32_t id;
    b3Vec3 upper;
    uint32_t moved;
} GpuAabb;

typedef struct GpuManifoldPoint
{
    b3Vec3 anchorA;
    float separation, baseSeparation;
    uint32_t featureId;
} GpuManifoldPoint;

typedef struct GpuManifold
{
    b3Vec3 normal;
    float twistImpulse;
    b3Vec3 frictionImpulse;
    uint32_t pointCount;
    b3Vec3 rollingImpulse;
    uint32_t pad0;
    float normalImpulse[4], totalNormalImpulse[4], normalVelocity[4];
    b3Vec3 offset;
    uint32_t pad1;
    GpuManifoldPoint points[4];
} GpuManifold;

typedef struct GpuCpuContact
{
    uint32_t bodyA, bodyB, manifoldStart, manifoldCount;
    float friction, restitution, rollingResistance;
    uint32_t color;
    b3Vec3 tangentVelocity;
    uint32_t pad;
} GpuCpuContact;

typedef struct GpuCpuImpulse
{
    b3Vec3 friction;
    float twist;
    b3Vec3 rolling;
    float pad;
    float normal[4], totalNormal[4], normalVelocity[4];
} GpuCpuImpulse;

typedef struct GpuHit
{
    uint32_t shapeA, shapeB;
    float speed;
    uint32_t bodyA;
    b3Vec3 point;
    uint32_t bodyB;
    b3Vec3 normal;
    float pad;
} GpuHit;

typedef struct GpuMotion
{
    uint32_t shapeA, shapeB;
    float slip, impulse;
    b3Vec3 position;
    float pad0;
    b3Vec3 normal;
    float pad1;
} GpuMotion;

typedef struct GpuParams
{
    float h, invH, contactSpeed, restitutionThreshold;
    float dynamicBias, dynamicMass, dynamicImpulse, maxLinearSpeed;
    float staticBias, staticMass, staticImpulse, maxAngularSpeed;
    b3Vec3 gravity;
    float linearSlop;
    float recycleDistance, hitThreshold, warmStart;
    uint32_t propagateRestitution;
    uint32_t listStride, cpuContactCount, cpuManifoldCount, cpuOverflowStart;
    uint32_t cpuOverflowCount, step, findAll;
    float cellSize;
    uint32_t gridMask, warmMask, constraintCapacity, bodyStride;
    uint32_t shapeStride;
    float motionSpeed, dt;
    uint32_t rules;
    uint32_t frozenGridMask, frozenCount, activeCount, tileCount;
    uint32_t worldFlags;
    uint32_t offActiveIds, offSortKeys, offSortIds;
    uint32_t offHullQueue, offBouncyList, offIntraRaw, offBoundaryList;
    uint32_t offRoundQueue, offBoxQueue;
    float invCellSize, invDt;
    float killY, waterTop;
} GpuParams;

_Static_assert( sizeof( GpuBodyProps ) == 160, "GpuBodyProps" );
_Static_assert( sizeof( GpuBodyPose ) == 64, "GpuBodyPose" );
_Static_assert( sizeof( GpuShapeGeom ) == 64, "GpuShapeGeom" );
_Static_assert( sizeof( GpuShapeMat ) == 64, "GpuShapeMat" );
_Static_assert( sizeof( GpuShapeUpload ) == 144, "GpuShapeUpload" );
_Static_assert( sizeof( GpuAabb ) == 32, "GpuAabb" );
_Static_assert( sizeof( GpuManifold ) == 208, "GpuManifold" );
_Static_assert( sizeof( GpuCpuContact ) == 48, "GpuCpuContact" );
_Static_assert( sizeof( GpuCpuImpulse ) == 80, "GpuCpuImpulse" );
_Static_assert( sizeof( GpuHit ) == 48, "GpuHit" );
_Static_assert( sizeof( GpuParams ) == 216, "GpuParams" );
_Static_assert( sizeof( GpuFastBody ) == 80, "GpuFastBody" );
_Static_assert( sizeof( b3GpuPose ) == 64, "b3GpuPose is the shaders' BodyResult" );
_Static_assert( sizeof( b3TreeNode ) == 32, "b3TreeNode is the shaders' TreeNode" );

#define SIZE_BODY 64
#define SIZE_STATE 64
#define SIZE_MASS 32
#define SIZE_WARM_ENTRY 64
#define SIZE_CONSTRAINT 64
#define SIZE_FRICTION_CONSTRAINT 32
#define SIZE_IMPULSES 64
#define SIZE_CONTACT_META 32
#define SIZE_CONTACT_DATA (SIZE_CONSTRAINT + SIZE_FRICTION_CONSTRAINT + SIZE_IMPULSES + SIZE_CONTACT_META)
#define SIZE_BOUNDARY_DELTA 32

typedef struct HullEntry
{
    const b3HullData* hull;
    uint64_t hash;
    uint32_t offset;
    bool largeFaces;
} HullEntry;

typedef enum ShapeKind
{
    KIND_NONE,
    KIND_CONVEX,
    KIND_FIXED,
    KIND_CPU,
    KIND_COUNT,
} ShapeKind;

struct b3GpuWorld
{
    GpuDevice* device;
    int minContacts;
    bool active;
    bool stepping;
    bool lost;
    bool restitution;

    uint32_t step;
    uint32_t cpuUntil;
    bool prepared;
    uint32_t nextRest;
    uint32_t restSteps;

    int bodyCapacity, shapeCapacity;
    GpuBodyProps* props;
    uint8_t* listed;
    int* dirtyBodies;
    int dirtyCount;
    uint8_t* treeDue;
    uint8_t* shapeKinds;
    uint8_t* shapeStatic;
    int kindCounts[KIND_COUNT];
    float cellSize;

    HullEntry* hulls;
    int hullTableSize, hullCount;
    uint32_t* hullWords;
    uint32_t hullWordCount, hullWordCapacity, hullWordsUploaded;

    // GPU buffers (compact SoA + tile-LDS + ping-pong warm table):
    GpuBuffer bodies, states, masses, bodyProps, awakeBodies;
    GpuBuffer shapes, shapeMats, aabbs, hullData, staticNodes;
    GpuBuffer contactData;
    GpuBuffer warm[2];
    GpuBuffer warmSlots[2];
    GpuBuffer grid, frozenGrid, frozenEntries, solverStates, intraContacts, boundaryDelta, tileMap;
    GpuBuffer lists, counters, args;
    // Uploads:
    GpuBuffer params, poseUpload, propsUpload, collideUpload, solveUpload;
    // Readbacks:
    GpuBuffer countersOut, fastOut, impulsesOut, hitsOut, motionsOut, wakesOut;
    // GPU-resident shared pose ping-pong buffers (no per-step CPU mirror):
    GpuBuffer results[2];

    // Lazy CPU staging caches (populated only on demand or before parallel CPU tasks):
    b3GpuPose* resultsStage[2];
    int resultsStageCap[2];
    b3AtomicInt resultsStageStep[2];
    uint32_t resultsSlotStep[2];
    GpuAabb* boxesStage;
    int boxesStageCap;
    b3AtomicInt boxesStageStep;
    b3AtomicInt stageLock;
    uint64_t* hashScratch;
    int hashScratchCap;
    bool listOpen;
    bool justEntered;

    int current;
    int warmCurr;
    bool warmCleared[2];
    uint32_t warmWritten[2];
    int lastContacts;
    int lastMaxQueue;
    uint32_t resultStep;
    uint32_t enteredStep;
    uint32_t treeStep;
    b3AtomicInt treeLock;
    bool cpuFindsAll;

    bool awakeChanged;
    uint32_t lastAwakeCount;
    b3AtomicInt poseCount, propsCount;
    int fastCount;
    b3AtomicInt bulletCount;
    int restingCount, movingCount, restfulCount;
    int frozenCount;
    bool frozenDirty;
    bool thawAll;
    GpuAabb thawBoxes[64];
    uint32_t thawBoxCount;
    bool staticNodesUploaded;
    bool woke;
    bool findAll;
    bool shapesWoke;

    int constraintCapacity;
    uint32_t warmTableSize;
    int lastCpuContacts;
    bool printTimes, neverFreeze;
    bool hitsApart;

    struct
    {
        const char* name;
        float ms;
    } laps[24];
    int lapCount;
    uint64_t lapTicks;

    int* cpuContactIds;
    int cpuContactCapacity;
    int solvedCpuContacts;

    int hitCount, motionCount, wakeCount;
    float slowestMotion, motionSpeed;

    uint64_t waitTicks;
    uint64_t paceTicks;
    float paceMs;
    bool paced;
    b3GpuStats stats;
};

static void* growArray( void* data, int oldCount, int newCount, size_t size, int fill )
{
    uint8_t* grown = b3Alloc( (size_t)newCount * size );
    if ( oldCount > 0 )
    {
        memcpy( grown, data, (size_t)oldCount * size );
        b3Free( data, (size_t)oldCount * size );
    }
    memset( grown + (size_t)oldCount * size, fill, (size_t)( newCount - oldCount ) * size );
    return grown;
}

static int growCapacity( int capacity, int needed )
{
    int grown = b3MaxInt( 256, capacity + capacity / 2 );
    return b3MaxInt( grown, needed );
}

static uint32_t powerOfTwo( uint32_t atLeast )
{
    uint32_t size = 1024;
    while ( size < atLeast )
    {
        size *= 2;
    }
    return size;
}

static void reserveBodies( b3World* world, int count )
{
    b3GpuWorld* gpu = world->gpu;
    int old = gpu->bodyCapacity;
    if ( count > old )
    {
        int capacity = growCapacity( old, count );
        world->gpuTouched.bodies = growArray( world->gpuTouched.bodies, old, capacity, 1, 0 );
        world->gpuTouched.stale = growArray( world->gpuTouched.stale, old, capacity, sizeof( b3AtomicInt ), 0 );
        int epoch = world->gpuTouched.gpuEpoch > 0 ? world->gpuTouched.gpuEpoch : 1;
        for ( int i = old; i < capacity; ++i )
            world->gpuTouched.stale[i].value = epoch;
        gpu->props = growArray( gpu->props, old, capacity, sizeof( GpuBodyProps ), 0xFF );
        gpu->listed = growArray( gpu->listed, old, capacity, 1, 0 );
        gpu->dirtyBodies = growArray( gpu->dirtyBodies, old, capacity, sizeof( int ), 0 );
        gpu->bodyCapacity = capacity;
    }
}

static void reserveShapes( b3World* world, int count )
{
    b3GpuWorld* gpu = world->gpu;
    int old = gpu->shapeCapacity;
    if ( count > old )
    {
        int capacity = growCapacity( old, count );
        world->gpuTouched.shapes = growArray( world->gpuTouched.shapes, old, capacity, 1, 0 );
        gpu->shapeKinds = growArray( gpu->shapeKinds, old, capacity, 1, 0 );
        gpu->shapeStatic = growArray( gpu->shapeStatic, old, capacity, 1, 0 );
        gpu->treeDue = growArray( gpu->treeDue, old, capacity, 1, 0 );
        gpu->shapeCapacity = capacity;
    }
}

static uint32_t gridCells( const b3GpuWorld* gpu )
{
    return powerOfTwo( 2u * (uint32_t)gpu->shapeCapacity );
}

static uint32_t scanAuxStart( uint32_t count )
{
    return ( ( count + 255u ) & ~255u );
}

static uint32_t scanTotalWords( uint32_t count )
{
    uint32_t l0 = scanAuxStart( count );
    uint32_t b1 = ( count + 255u ) / 256u;
    uint32_t l1 = scanAuxStart( b1 );
    uint32_t b2 = ( b1 + 255u ) / 256u;
    uint32_t l2 = scanAuxStart( b2 );
    return l0 + l1 + l2 + 256u;
}

static void computeListOffsets( const b3GpuWorld* gpu, uint32_t* offActiveIds, uint32_t* offSortKeys, uint32_t* offSortIds,
                                uint32_t* offHullQueue, uint32_t* offRoundQueue, uint32_t* offBoxQueue,
                                uint32_t* offBouncyList, uint32_t* offIntraRaw,
                                uint32_t* offBoundaryList, uint32_t* offLargeShapes, uint32_t* total )
{
    uint32_t bs = (uint32_t)gpu->bodyCapacity;
    uint32_t cc = (uint32_t)gpu->constraintCapacity;
    uint32_t ss = (uint32_t)gpu->shapeCapacity;
    uint32_t at = 0;
    *offActiveIds = at; at += bs;
    *offSortKeys = at; at += 2u * bs;
    *offSortIds = at; at += 2u * bs;
    *offHullQueue = at; at += 2u * cc;
    *offRoundQueue = at; at += 2u * cc;
    *offBoxQueue = at; at += 2u * cc;
    *offBouncyList = at; at += cc;
    *offIntraRaw = at; at += 2u * cc;
    *offBoundaryList = at; at += cc;
    *offLargeShapes = at; at += ss;
    *total = at;
}

// --- Hulls ---

static uint32_t packHull( b3GpuWorld* gpu, const b3HullData* hull, bool* largeFaces )
{
    int V = hull->vertexCount, F = hull->faceCount, E = hull->edgeCount;
    uint32_t vectors = (uint32_t)( 2 + V + F + 3 * ( E / 2 ) + ( E + 3 ) / 4 + ( F + 15 ) / 16 );
    uint32_t needed = gpu->hullWordCount + 4u * vectors;
    if ( needed > gpu->hullWordCapacity )
    {
        int capacity = growCapacity( (int)gpu->hullWordCapacity, (int)needed );
        gpu->hullWords = growArray( gpu->hullWords, (int)gpu->hullWordCapacity, capacity, 4, 0 );
        gpu->hullWordCapacity = (uint32_t)capacity;
    }
    uint32_t offset = gpu->hullWordCount / 4u;
    uint32_t* w = gpu->hullWords + gpu->hullWordCount;
    float* f = (float*)w;
    gpu->hullWordCount = needed;

    const b3HullVertex* vertices = b3GetHullVertices( hull );
    const b3Vec3* points = b3GetHullPoints( hull );
    const b3Plane* planes = b3GetHullPlanes( hull );
    const b3HullHalfEdge* edges = b3GetHullEdges( hull );
    const b3HullFace* faces = b3GetHullFaces( hull );

    f[0] = hull->center.x;
    f[1] = hull->center.y;
    f[2] = hull->center.z;
    f[3] = hull->innerRadius;
    w[4] = (uint32_t)V;
    w[5] = (uint32_t)F;
    w[6] = (uint32_t)E;
    w[7] = 0;
    int at = 8;
    for ( int i = 0; i < V; ++i, at += 4 )
    {
        memcpy( f + at, points + i, sizeof( b3Vec3 ) );
        w[at + 3] = vertices[i].edge;
    }
    for ( int i = 0; i < F; ++i, at += 4 )
    {
        memcpy( f + at, planes + i, sizeof( b3Plane ) );
    }
    for ( int i = 0; i < E; i += 2, at += 12 )
    {
        b3Vec3 p = points[edges[i].origin];
        b3Vec3 d = b3Sub( points[edges[i + 1].origin], p );
        memcpy( f + at, &p, sizeof( b3Vec3 ) );
        memcpy( f + at + 3, &d, sizeof( b3Vec3 ) );
        memcpy( f + at + 6, &planes[edges[i].face].normal, sizeof( b3Vec3 ) );
        memcpy( f + at + 9, &planes[edges[i + 1].face].normal, sizeof( b3Vec3 ) );
    }
    for ( int i = 0; i < E; ++i )
    {
        w[at + i] = (uint32_t)edges[i].next | ( (uint32_t)edges[i].origin << 8 ) | ( (uint32_t)edges[i].face << 16 );
    }
    at += 4 * ( ( E + 3 ) / 4 );
    *largeFaces = false;
    for ( int i = 0; i < F; ++i )
    {
        w[at + i / 4] |= (uint32_t)faces[i].edge << ( 8 * ( i & 3 ) );
        int corners = 0;
        int edge = faces[i].edge;
        do
        {
            corners += 1;
            edge = edges[edge].next;
        }
        while ( edge != faces[i].edge && corners < 256 );
        *largeFaces = *largeFaces || corners > 8;
    }
    return offset;
}

static HullEntry* findHull( HullEntry* table, int size, const b3HullData* hull )
{
    uint64_t key = (uint64_t)(uintptr_t)hull;
    key = ( key >> 4 ) * 0x9E3779B97F4A7C15ull;
    int i = (int)( key >> 32 ) & ( size - 1 );
    while ( table[i].hull != NULL && table[i].hull != hull )
    {
        i = ( i + 1 ) & ( size - 1 );
    }
    return table + i;
}

static const HullEntry* addHull( b3GpuWorld* gpu, const b3HullData* hull )
{
    if ( 2 * ( gpu->hullCount + 1 ) > gpu->hullTableSize )
    {
        int size = b3MaxInt( 64, 2 * gpu->hullTableSize );
        HullEntry* table = b3AllocZero( (size_t)size * sizeof( HullEntry ) );
        for ( int i = 0; i < gpu->hullTableSize; ++i )
        {
            if ( gpu->hulls[i].hull != NULL )
            {
                *findHull( table, size, gpu->hulls[i].hull ) = gpu->hulls[i];
            }
        }
        if ( gpu->hulls != NULL )
        {
            b3Free( gpu->hulls, (size_t)gpu->hullTableSize * sizeof( HullEntry ) );
        }
        gpu->hulls = table;
        gpu->hullTableSize = size;
    }
    HullEntry* entry = findHull( gpu->hulls, gpu->hullTableSize, hull );
    if ( entry->hull == NULL || entry->hash != hull->hash )
    {
        gpu->hullCount += entry->hull == NULL ? 1 : 0;
        entry->hull = hull;
        entry->hash = hull->hash;
        entry->offset = packHull( gpu, hull, &entry->largeFaces );
    }
    return entry;
}

// Auto-detect an oriented/axis-aligned box hull (8 vertices, 6 orthogonal faces, 24 half-edges).
static bool tryExtractBox( const b3HullData* hull, float outHalf[3], float outCenter[3], float outQuat[4] )
{
    if ( hull->vertexCount != 8 || hull->faceCount != 6 || hull->edgeCount != 24 )
    {
        return false;
    }
    const b3Plane* planes = b3GetHullPlanes( hull );
    const b3Vec3* pts = b3GetHullPoints( hull );
    bool used[6] = { false };
    b3Vec3 axes[3];
    float dPos[3], dNeg[3];
    int axisCount = 0;
    for ( int i = 0; i < 6 && axisCount < 3; ++i )
    {
        if ( used[i] ) continue;
        int opp = -1;
        for ( int j = i + 1; j < 6; ++j )
        {
            if ( !used[j] && b3Dot( planes[i].normal, planes[j].normal ) < -0.9999f )
            {
                opp = j;
                break;
            }
        }
        if ( opp < 0 ) return false;
        for ( int a = 0; a < axisCount; ++a )
        {
            if ( fabsf( b3Dot( axes[a], planes[i].normal ) ) > 1e-4f )
                return false;
        }
        used[i] = used[opp] = true;
        axes[axisCount] = planes[i].normal;
        dPos[axisCount] = planes[i].offset;
        dNeg[axisCount] = planes[opp].offset;
        axisCount += 1;
    }
    if ( axisCount != 3 ) return false;

    // Ensure right-handed orthonormal frame
    if ( b3Dot( b3Cross( axes[0], axes[1] ), axes[2] ) < 0.0f )
    {
        axes[2] = b3Neg( axes[2] );
        float tmp = dPos[2];
        dPos[2] = dNeg[2];
        dNeg[2] = tmp;
    }
    b3Vec3 center = { 0 };
    for ( int a = 0; a < 3; ++a )
    {
        float half = 0.5f * ( dPos[a] + dNeg[a] );
        float c = 0.5f * ( dPos[a] - dNeg[a] );
        if ( half <= 1e-5f ) return false;
        outHalf[a] = half;
        center = b3MulAdd( center, c, axes[a] );
    }
    // Verify all 8 vertices lie on the box corners
    for ( int v = 0; v < 8; ++v )
    {
        b3Vec3 d = b3Sub( pts[v], center );
        for ( int a = 0; a < 3; ++a )
        {
            if ( fabsf( fabsf( b3Dot( d, axes[a] ) ) - outHalf[a] ) > 1e-3f )
                return false;
        }
    }
    outCenter[0] = center.x;
    outCenter[1] = center.y;
    outCenter[2] = center.z;

    // Rotation matrix [axes[0] axes[1] axes[2]] -> unit quaternion (Shepperd)
    float m00 = axes[0].x, m01 = axes[1].x, m02 = axes[2].x;
    float m10 = axes[0].y, m11 = axes[1].y, m12 = axes[2].y;
    float m20 = axes[0].z, m21 = axes[1].z, m22 = axes[2].z;
    float trace = m00 + m11 + m22;
    float qx, qy, qz, qw;
    if ( trace > 0.0f )
    {
        float s = 0.5f / sqrtf( trace + 1.0f );
        qw = 0.25f / s;
        qx = ( m21 - m12 ) * s;
        qy = ( m02 - m20 ) * s;
        qz = ( m10 - m01 ) * s;
    }
    else if ( m00 > m11 && m00 > m22 )
    {
        float s = 2.0f * sqrtf( 1.0f + m00 - m11 - m22 );
        qw = ( m21 - m12 ) / s;
        qx = 0.25f * s;
        qy = ( m01 + m10 ) / s;
        qz = ( m02 + m20 ) / s;
    }
    else if ( m11 > m22 )
    {
        float s = 2.0f * sqrtf( 1.0f + m11 - m00 - m22 );
        qw = ( m02 - m20 ) / s;
        qx = ( m01 + m10 ) / s;
        qy = 0.25f * s;
        qz = ( m12 + m21 ) / s;
    }
    else
    {
        float s = 2.0f * sqrtf( 1.0f + m22 - m00 - m11 );
        qw = ( m10 - m01 ) / s;
        qx = ( m02 + m20 ) / s;
        qy = ( m12 + m21 ) / s;
        qz = 0.25f * s;
    }
    float invLen = 1.0f / sqrtf( qx * qx + qy * qy + qz * qz + qw * qw );
    outQuat[0] = qx * invLen;
    outQuat[1] = qy * invLen;
    outQuat[2] = qz * invLen;
    outQuat[3] = qw * invLen;
    return true;
}

static void lap( b3GpuWorld* gpu, const char* name )
{
    if ( gpu->printTimes == false ) return;
    int i = 0;
    while ( i < gpu->lapCount && strcmp( gpu->laps[i].name, name ) != 0 ) i += 1;
    if ( i == gpu->lapCount )
    {
        if ( i == (int)( sizeof( gpu->laps ) / sizeof( gpu->laps[0] ) ) ) return;
        gpu->laps[gpu->lapCount++].name = name;
    }
    gpu->laps[i].ms += gpu->lapTicks != 0 ? b3GetMilliseconds( gpu->lapTicks ) : 0.0f;
    gpu->lapTicks = b3GetTicks();
}

// --- Hooks called by Box3D ---

void b3GpuBodyMade( b3World* world, int bodyId )
{
    reserveBodies( world, bodyId + 1 );
    world->gpuTouched.bodies[bodyId] = 1;
    b3AtomicStoreInt( world->gpuTouched.stale + bodyId, world->gpuTouched.gpuEpoch );
}

void b3GpuBodyWoke( b3World* world, int bodyId )
{
    world->gpuTouched.bodies[bodyId] = 1;
    b3AtomicStoreInt( world->gpuTouched.stale + bodyId, world->gpuTouched.gpuEpoch );
    int shapeId = world->bodies.data[bodyId].headShapeId;
    while ( shapeId != B3_NULL_INDEX )
    {
        world->gpuTouched.shapes[shapeId] |= b3_gpuTouchBounds | SHAPE_WOKE;
        shapeId = world->shapes.data[shapeId].nextShapeId;
    }
    world->gpu->shapesWoke = true;
    world->gpu->woke = true;
    world->gpu->frozenDirty = true;
}

void b3GpuShapeMade( b3World* world, int shapeId )
{
    reserveShapes( world, shapeId + 1 );
    world->gpuTouched.shapes[shapeId] = b3_gpuTouchShape | b3_gpuTouchBounds | b3_gpuNewShape;
    world->gpu->treeDue[shapeId] = 0;
    int bodyId = world->shapes.data[shapeId].bodyId;
    if ( bodyId >= 0 && bodyId < world->gpu->bodyCapacity )
    {
        world->gpuTouched.bodies[bodyId] = 1;
    }
}

#define FOR_TOUCHED( bytes, count, id )                                                                                \
    for ( int word_ = 0; word_ < ( count ); word_ += 8 )                                                               \
        if ( nextWord( bytes, word_, count ) != 0 )                                                                    \
            for ( int id = word_; id < b3MinInt( word_ + 8, count ); ++id )                                            \
                if ( ( bytes )[id] != 0 )

static inline uint64_t nextWord( const uint8_t* bytes, int at, int count )
{
    uint64_t word = 0;
    memcpy( &word, bytes + at, (size_t)b3MinInt( 8, count - at ) );
    return word;
}

static bool isConvex( b3ShapeType type )
{
    return type == b3_sphereShape || type == b3_capsuleShape || type == b3_hullShape;
}

static ShapeKind findKind( const b3World* world, int shapeId )
{
    const b3Shape* shape = world->shapes.data + shapeId;
    if ( shape->id != shapeId || shape->sensorIndex != B3_NULL_INDEX || shape->proxyKey == B3_NULL_INDEX )
        return KIND_NONE;
    if ( ( shape->flags & b3_enableContactEvents ) != 0 )
        return KIND_CPU;
    if ( isConvex( shape->type ) )
        return KIND_CONVEX;
    return world->bodies.data[shape->bodyId].type == b3_dynamicBody ? KIND_CPU : KIND_FIXED;
}

static void noteShape( b3World* world, int shapeId )
{
    b3GpuWorld* gpu = world->gpu;
    ShapeKind kind = findKind( world, shapeId );
    gpu->kindCounts[gpu->shapeKinds[shapeId]] -= 1;
    gpu->kindCounts[kind] += 1;
    gpu->shapeKinds[shapeId] = (uint8_t)kind;
}

static void packManifold( GpuManifold* out, const b3Manifold* m )
{
    GpuManifold g = { 0 };
    g.normal = m->normal;
    g.twistImpulse = m->twistImpulse;
    g.frictionImpulse = m->frictionImpulse;
    g.pointCount = (uint32_t)m->pointCount;
    g.rollingImpulse = m->rollingImpulse;
    for ( int i = 0; i < m->pointCount; ++i )
    {
        const b3ManifoldPoint* p = m->points + i;
        g.points[i] = ( GpuManifoldPoint ){
            .anchorA = p->anchorA,
            .separation = p->separation,
            .baseSeparation = p->baseSeparation,
            .featureId = p->featureId,
        };
        g.normalImpulse[i] = p->normalImpulse;
        g.totalNormalImpulse[i] = p->totalNormalImpulse;
        g.normalVelocity[i] = p->normalVelocity;
        g.offset = b3Sub( p->anchorB, p->anchorA );
    }
    memcpy( out, &g, sizeof( g ) );
}

static void packSym( float out[6], const b3Matrix3* m )
{
    out[0] = m->cx.x;
    out[1] = m->cy.x;
    out[2] = m->cz.x;
    out[3] = m->cy.y;
    out[4] = m->cz.y;
    out[5] = m->cz.z;
}

static GpuBodyProps makeProps( const b3Body* body, const b3BodySim* sim )
{
    GpuBodyProps p = { 0 };
    p.id = (uint32_t)sim->bodyId;
    p.headShape = body->headShapeId != B3_NULL_INDEX ? (uint32_t)body->headShapeId : NO_SHAPE;
    p.localCenter = sim->localCenter;
    p.linearDamping = sim->linearDamping;
    p.angularDamping = sim->angularDamping;
    p.gravityScale = sim->gravityScale;
    p.sleepSpeed = -1.0f;
    p.fastMotion = FLT_MAX;
    if ( body->setIndex == b3_awakeSet )
    {
        p.invMass = sim->invMass;
        p.maxExtent = sim->maxExtent;
        packSym( p.invInertia, &sim->invInertiaLocal );
        packSym( p.inertia, &sim->inertia );
        p.force = sim->force;
        p.torque = sim->torque;
        p.sleepSpeed = ( body->flags & b3_enableSleep ) != 0 ? body->sleepThreshold : -1.0f;
        p.fastMotion = body->type == b3_dynamicBody ? body->safetyFactor * sim->minExtent : FLT_MAX;
    }
    return p;
}

static bool hasCpuShape( const b3World* world, const b3Body* body )
{
    for ( int id = body->headShapeId; id != B3_NULL_INDEX; id = world->shapes.data[id].nextShapeId )
    {
        const b3Shape* shape = world->shapes.data + id;
        if ( shape->proxyKey != B3_NULL_INDEX && isConvex( shape->type ) == false )
            return true;
    }
    return false;
}

static GpuBodyPose makePose( const b3World* world, const b3Body* body, const b3BodySim* sim )
{
    GpuBodyPose p = { 0 };
    p.q = sim->transform.q;
    p.center = sim->center;
    p.id = (uint32_t)sim->bodyId;
    if ( body->setIndex == b3_awakeSet )
    {
        const b3BodyState* state = b3GetSolverSet( (b3World*)world, b3_awakeSet )->bodyStates.data + body->localIndex;
        p.v = state->linearVelocity;
        p.w = state->angularVelocity;
        p.sleepTime = body->sleepTime;
        p.flags = sim->flags | state->flags | GPU_BODY_AWAKE | ( hasCpuShape( world, body ) ? GPU_BODY_ON_CPU : 0 );
    }
    else
    {
        p.flags = ( sim->flags & ~b3_dynamicFlag ) | ( body->setIndex == b3_staticSet ? GPU_BODY_STATIC : GPU_BODY_ASLEEP );
        p.flags |= body->setIndex != b3_staticSet && body->type == b3_dynamicBody ? GPU_BODY_ASLEEP_DYNAMIC : 0;
    }
    return p;
}

static void pauseThread( void )
{
#if defined( _M_X64 ) || defined( __x86_64__ )
    _mm_pause();
#endif
}

static b3GpuPose* ensureResultsStaged( b3World* world, int slot )
{
    b3GpuWorld* gpu = world->gpu;
    int count = b3MinInt( world->bodies.count, (int)( gpu->results[slot].size / sizeof( b3GpuPose ) ) );
    if ( count <= 0 || gpu->results[slot].resource == NULL )
        return NULL;
    uint32_t wantStep = gpu->resultsSlotStep[slot];
    if ( wantStep == 0 || wantStep < gpu->enteredStep )
        return NULL;
    if ( (uint32_t)b3AtomicLoadInt( &gpu->resultsStageStep[slot] ) == wantStep && gpu->resultsStageCap[slot] >= count )
        return gpu->resultsStage[slot];
    while ( b3AtomicCompareExchangeInt( &gpu->stageLock, 0, 1 ) == false ) pauseThread();
    if ( (uint32_t)b3AtomicLoadInt( &gpu->resultsStageStep[slot] ) != wantStep || gpu->resultsStageCap[slot] < count )
    {
        if ( gpu->resultsStageCap[slot] < count )
        {
            int newCap = growCapacity( gpu->resultsStageCap[slot], count );
            gpu->resultsStage[slot] = growArray( gpu->resultsStage[slot], gpu->resultsStageCap[slot], newCap, sizeof( b3GpuPose ), 0 );
            gpu->resultsStageCap[slot] = newCap;
        }
        if ( gpu->listOpen == false && gpuReadbackBuffer( gpu->device, &gpu->results[slot], 0, gpu->resultsStage[slot], (uint64_t)count * sizeof( b3GpuPose ) ) )
            b3AtomicStoreInt( &gpu->resultsStageStep[slot], (int)wantStep );
        else if ( gpu->listOpen == false )
            gpu->lost = true;
    }
    b3GpuPose* out = gpu->resultsStage[slot];
    b3AtomicStoreInt( &gpu->stageLock, 0 );
    return out;
}

static GpuAabb* ensureBoxesStaged( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    int count = b3MinInt( world->shapes.count, (int)( gpu->aabbs.size / sizeof( GpuAabb ) ) );
    if ( count <= 0 || gpu->aabbs.resource == NULL )
        return NULL;
    uint32_t wantStep = gpu->resultStep;
    if ( wantStep == 0 || wantStep < gpu->enteredStep )
        return NULL;
    if ( (uint32_t)b3AtomicLoadInt( &gpu->boxesStageStep ) == wantStep && gpu->boxesStageCap >= count )
        return gpu->boxesStage;
    while ( b3AtomicCompareExchangeInt( &gpu->stageLock, 0, 1 ) == false ) pauseThread();
    if ( (uint32_t)b3AtomicLoadInt( &gpu->boxesStageStep ) != wantStep || gpu->boxesStageCap < count )
    {
        if ( gpu->boxesStageCap < count )
        {
            int newCap = growCapacity( gpu->boxesStageCap, count );
            gpu->boxesStage = growArray( gpu->boxesStage, gpu->boxesStageCap, newCap, sizeof( GpuAabb ), 0 );
            gpu->boxesStageCap = newCap;
        }
        if ( gpu->listOpen == false && gpuReadbackBuffer( gpu->device, &gpu->aabbs, 0, gpu->boxesStage, (uint64_t)count * sizeof( GpuAabb ) ) )
            b3AtomicStoreInt( &gpu->boxesStageStep, (int)wantStep );
        else if ( gpu->listOpen == false )
            gpu->lost = true;
    }
    GpuAabb* out = gpu->boxesStage;
    b3AtomicStoreInt( &gpu->stageLock, 0 );
    return out;
}

static b3GpuPose* findResult( b3World* world, int bodyId )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu->resultStep == 0 || gpu->resultStep < gpu->enteredStep )
        return NULL;
    b3GpuPose* results = ensureResultsStaged( world, gpu->current );
    return results != NULL && bodyId < gpu->resultsStageCap[gpu->current] && results[bodyId].step == gpu->resultStep ? results + bodyId : NULL;
}

static const b3GpuPose* latestResult( b3World* world, int bodyId )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu->resultStep == 0 || gpu->resultStep < gpu->enteredStep )
        return NULL;
    const b3GpuPose* best = NULL;
    for ( int s = 0; s < 2; ++s )
    {
        b3GpuPose* results = ensureResultsStaged( world, s );
        if ( results == NULL || bodyId >= gpu->resultsStageCap[s] )
            continue;
        uint32_t st = results[bodyId].step;
        if ( st >= gpu->enteredStep && st <= gpu->resultStep && ( best == NULL || st > best->step ) )
            best = results + bodyId;
    }
    return best;
}

static bool packBody( b3World* world, int id, GpuBodyPose* pose, GpuBodyProps* props, bool* propsChanged )
{
    b3GpuWorld* gpu = world->gpu;
    const b3Body* body = world->bodies.data + id;
    bool isAwake = body->setIndex == b3_awakeSet;
    if ( isAwake )
        B3_GPU_SYNC_BODY( world, id );
    const b3BodySim* sim = b3GetSolverSet( world, body->setIndex )->bodySims.data + body->localIndex;
    *props = makeProps( body, sim );
    *propsChanged = memcmp( gpu->props + id, props, sizeof( *props ) ) != 0;
    if ( *propsChanged )
    {
        gpu->props[id] = *props;
        gpu->props[id].force = b3Vec3_zero;
        gpu->props[id].torque = b3Vec3_zero;
    }
    *pose = makePose( world, body, sim );
    if ( isAwake == false )
        return true;
    const b3GpuPose* known = latestResult( world, id );
    b3GpuPose now = { sim->transform.q, sim->transform.p, gpu->step - 1, pose->v, pose->sleepTime, pose->w, pose->flags };
    if ( *propsChanged == false && known != NULL )
    {
        b3GpuPose cmp = now;
        cmp.step = known->step;
        cmp.flags = pose->flags | ( known->flags & b3_isSpeedCapped );
        if ( memcmp( known, &cmp, sizeof( cmp ) ) == 0 )
            return false;
    }
    if ( gpu->resultsStage[gpu->current] != NULL && id < gpu->resultsStageCap[gpu->current] )
        memcpy( gpu->resultsStage[gpu->current] + id, &now, sizeof( now ) );
    return true;
}

static void addThawBox( b3GpuWorld* gpu, b3AABB box )
{
    if ( gpu->thawAll )
        return;
    if ( box.lowerBound.x > box.upperBound.x || gpu->thawBoxCount >= 64u )
    {
        gpu->thawAll = true;
        gpu->thawBoxCount = 0u;
        return;
    }
    GpuAabb tb = { 0 };
    tb.lower = ( b3Vec3 ){ box.lowerBound.x - 0.5f, box.lowerBound.y - 0.5f, box.lowerBound.z - 0.5f };
    tb.upper = ( b3Vec3 ){ box.upperBound.x + 0.5f, box.upperBound.y + 0.5f, box.upperBound.z + 0.5f };
    gpu->thawBoxes[gpu->thawBoxCount++] = tb;
}

static void gatherDirty( b3World* world, bool onlyAwake )
{
    b3GpuWorld* gpu = world->gpu;
    uint8_t* touched = world->gpuTouched.bodies;
    gpu->dirtyCount = 0;
    FOR_TOUCHED( touched, world->bodies.count, id )
    {
        const b3Body* body = world->bodies.data + id;
        bool there = body->id == id && body->setIndex != b3_disabledSet && body->setIndex != B3_NULL_INDEX;
        bool isAwake = there && body->setIndex == b3_awakeSet;
        if ( onlyAwake && there && isAwake == false )
            continue;
        touched[id] = 0;
        bool wasListed = gpu->listed[id] != 0;
        gpu->awakeChanged = gpu->awakeChanged || isAwake != wasListed;
        gpu->listed[id] = isAwake ? 1 : 0;
        if ( there )
            gpu->dirtyBodies[gpu->dirtyCount++] = id;
        else if ( wasListed )
        {
            bool anyShape = false;
            for ( int sid = body->headShapeId; sid != B3_NULL_INDEX; sid = world->shapes.data[sid].nextShapeId )
            {
                addThawBox( gpu, world->fatAABBs.data[sid] );
                anyShape = true;
            }
            if ( !anyShape )
                gpu->thawAll = true;
        }
    }
}

#define BODY_BLOCK 64
static void packBodiesTask( int startIndex, int endIndex, int workerIndex, void* context )
{
    B3_UNUSED( workerIndex );
    b3World* world = ( (b3StepContext*)context )->world;
    b3GpuWorld* gpu = world->gpu;
    int i = startIndex;
    for ( ; i < b3MinInt( endIndex, gpu->dirtyCount ); ++i )
    {
        GpuBodyPose pose;
        GpuBodyProps props;
        bool propsChanged;
        if ( packBody( world, gpu->dirtyBodies[i], &pose, &props, &propsChanged ) )
        {
            int slot = b3AtomicFetchAddInt( &gpu->poseCount, 1 );
            memcpy( (GpuBodyPose*)gpu->poseUpload.mapped + slot, &pose, sizeof( pose ) );
        }
        if ( propsChanged )
        {
            int slot = b3AtomicFetchAddInt( &gpu->propsCount, 1 );
            memcpy( (GpuBodyProps*)gpu->propsUpload.mapped + slot, &props, sizeof( props ) );
        }
    }
    int list = 0, first = gpu->dirtyCount;
    while ( i < endIndex )
    {
        const b3GraphColor* color = world->constraintGraph.colors + list / 2;
        bool inGraph = list < 2 * B3_GRAPH_COLOR_COUNT;
        const b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
        int count = inGraph == false ? awakeSet->contactIndices.count : ( list & 1 ) != 0 ? color->contacts.count : color->convexContacts.count;
        for ( ; i < b3MinInt( endIndex, first + count ); ++i )
        {
            int at = i - first;
            int id = inGraph == false      ? awakeSet->contactIndices.data[at]
                     : ( list & 1 ) != 0 ? color->contacts.data[at].contactId
                                         : color->convexContacts.data[at];
            const b3Contact* contact = world->contacts.data + id;
            B3_GPU_SYNC_BODY( world, contact->edges[0].bodyId );
            B3_GPU_SYNC_BODY( world, contact->edges[1].bodyId );
        }
        first += count;
        list += 1;
        B3_ASSERT( list <= 2 * B3_GRAPH_COLOR_COUNT + 1 );
    }
}

static GpuShapeUpload makeShape( b3World* world, int shapeId, bool isNew )
{
    b3GpuWorld* gpu = world->gpu;
    const b3Shape* shape = world->shapes.data + shapeId;
    GpuShapeUpload u = { 0 };
    u.id = (uint32_t)shapeId;
    u.geom.q[3] = 1.0f;
    u.geom.meta[0] = (uint32_t)shape->bodyId;
    u.geom.meta[1] = (uint32_t)shape->type;
    u.geom.meta[2] = gpu->shapeKinds[shapeId] != KIND_CONVEX ? SHAPE_NO_PAIRS : 0u;
    uint32_t nextBits = NO_SHAPE;
    memcpy( &u.geom.p1[3], &nextBits, 4 );
    u.mat.group = shape->filter.groupIndex;
    u.mat.category = shape->filter.categoryBits;
    u.mat.mask = shape->filter.maskBits;
    u.mat.born = isNew ? gpu->step : 0u;
    u.mat.changed = gpu->step;
    u.mat.margin = shape->aabbMargin;
    u.mat.fastMotion = FLT_MAX;
    if ( shape->id != shapeId || shape->proxyKey == B3_NULL_INDEX || isConvex( shape->type ) == false )
    {
        u.geom.meta[2] = SHAPE_NO_PAIRS;
        return u;
    }
    nextBits = shape->nextShapeId != B3_NULL_INDEX ? (uint32_t)shape->nextShapeId : NO_SHAPE;
    memcpy( &u.geom.p1[3], &nextBits, 4 );
    u.geom.meta[2] |= SHAPE_BOUNDED;
    const b3SurfaceMaterial* material = b3GetShapeMaterials( shape );
    u.mat.friction = material->friction;
    u.mat.restitution = material->restitution;
    u.mat.rollingResistance = material->rollingResistance;
    u.mat.tangentVelocity = material->tangentVelocity;
    gpu->restitution = gpu->restitution || u.mat.restitution > 0.0f;
    if ( shape->type == b3_sphereShape )
    {
        u.geom.p0[0] = shape->sphere.center.x;
        u.geom.p0[1] = shape->sphere.center.y;
        u.geom.p0[2] = shape->sphere.center.z;
        u.geom.p0[3] = shape->sphere.radius;
        u.geom.p1[0] = shape->sphere.center.x;
        u.geom.p1[1] = shape->sphere.center.y;
        u.geom.p1[2] = shape->sphere.center.z;
        u.mat.rollingRadius = shape->sphere.radius;
    }
    else if ( shape->type == b3_capsuleShape )
    {
        u.geom.p0[0] = shape->capsule.center1.x;
        u.geom.p0[1] = shape->capsule.center1.y;
        u.geom.p0[2] = shape->capsule.center1.z;
        u.geom.p0[3] = shape->capsule.radius;
        u.geom.p1[0] = shape->capsule.center2.x;
        u.geom.p1[1] = shape->capsule.center2.y;
        u.geom.p1[2] = shape->capsule.center2.z;
        u.mat.rollingRadius = shape->capsule.radius;
    }
    else
    {
        float half[3], center[3], quat[4];
        if ( tryExtractBox( shape->hull, half, center, quat ) )
        {
            // Analytical OBB: ZERO hullData fetches!
            u.geom.meta[1] = SHAPE_BOX;
            u.geom.p0[0] = half[0];
            u.geom.p0[1] = half[1];
            u.geom.p0[2] = half[2];
            u.geom.p0[3] = 0.0f;
            u.geom.p1[0] = center[0];
            u.geom.p1[1] = center[1];
            u.geom.p1[2] = center[2];
            memcpy( u.geom.q, quat, sizeof( quat ) );
            u.mat.rollingRadius = 0.25f * shape->hull->innerRadius;
        }
        else
        {
            const HullEntry* hull = addHull( gpu, shape->hull );
            u.geom.p0[0] = shape->hull->aabb.lowerBound.x;
            u.geom.p0[1] = shape->hull->aabb.lowerBound.y;
            u.geom.p0[2] = shape->hull->aabb.lowerBound.z;
            u.geom.p0[3] = 0.0f;
            u.geom.p1[0] = shape->hull->aabb.upperBound.x;
            u.geom.p1[1] = shape->hull->aabb.upperBound.y;
            u.geom.p1[2] = shape->hull->aabb.upperBound.z;
            u.geom.meta[3] = hull->offset;
            u.mat.rollingRadius = 0.25f * shape->hull->innerRadius;
            u.geom.meta[2] |= hull->largeFaces ? SHAPE_LARGE_FACES : 0u;
        }
    }
    u.mat.fastMotion = world->bodies.data[shape->bodyId].safetyFactor * b3ComputeShapeMinExtent( shape, shape->localCentroid );
    bool recycle = ( shape->flags & b3_enableSpeculative ) != 0 &&
                   ( world->bodies.data[shape->bodyId].flags & b3_enableContactRecycling ) != 0;
    u.geom.meta[2] |= recycle ? SHAPE_CAN_RECYCLE : 0u;
    u.geom.meta[2] |= ( shape->flags & b3_enableHitEvents ) != 0 ? SHAPE_HIT_EVENTS : 0u;
    return u;
}

#define MOST_LARGE_SHAPES 48
#define SIZE_BUCKET_SHIFT 21
#define FIRST_SIZE_BUCKET ( ( 127 - 32 ) << 2 )
static int bucketOf( const b3AABB* box, float margin )
{
    b3Vec3 size = b3Sub( box->upperBound, box->lowerBound );
    float extent = b3MaxFloat( size.x, b3MaxFloat( size.y, size.z ) ) - 2.0f * margin;
    if ( extent < 0.01f ) extent = 0.01f;
    int32_t bits;
    memcpy( &bits, &extent, 4 );
    return b3ClampInt( ( bits >> SIZE_BUCKET_SHIFT ) - FIRST_SIZE_BUCKET, 1, 255 );
}
static float findCellSize( const uint32_t bucketCounts[256] )
{
    int larger = 0;
    int bucket = 255;
    while ( bucket > 1 && larger + (int)bucketCounts[bucket] <= MOST_LARGE_SHAPES )
    {
        larger += (int)bucketCounts[bucket];
        bucket -= 1;
    }
    int32_t bits = ( bucket + 1 + FIRST_SIZE_BUCKET ) << SIZE_BUCKET_SHIFT;
    float size;
    memcpy( &size, &bits, 4 );
    // 14-cell half-neighborhood requires cellSize >= 1.001 * maxNormalDiameter!
    return 1.001f * b3MaxFloat( size, 0.05f );
}

// --- CPU Readback & Sync ---

static b3AABB currentBox( b3World* world, int shapeId )
{
    const GpuAabb* boxes = ensureBoxesStaged( world );
    if ( boxes == NULL || ( world->gpuTouched.shapes[shapeId] & b3_gpuTouchBounds ) != 0 )
        return world->fatAABBs.data[shapeId];
    return ( b3AABB ){ boxes[shapeId].lower, boxes[shapeId].upper };
}

static void applyResult( b3World* world, b3Body* body, const b3GpuPose* r )
{
    b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    b3BodySim* sim = awakeSet->bodySims.data + body->localIndex;
    b3BodyState* state = awakeSet->bodyStates.data + body->localIndex;
    sim->transform = ( b3WorldTransform ){ r->p, r->q };
    sim->center = b3TransformWorldPoint( sim->transform, sim->localCenter );
    sim->center0 = sim->center;
    sim->rotation0 = r->q;
    b3Matrix3 turn = b3MakeMatrixFromQuat( r->q );
    sim->invInertiaWorld = b3MulMM( b3MulMM( turn, sim->invInertiaLocal ), b3Transpose( turn ) );
    sim->force = b3Vec3_zero;
    sim->torque = b3Vec3_zero;
    sim->flags = ( sim->flags & ~( b3_isFast | b3_bodyTransientFlags ) ) | ( r->flags & b3_isFast );
    body->flags = ( body->flags & ~b3_bodyTransientFlags ) | ( r->flags & b3_isSpeedCapped );
    body->sleepTime = r->sleepTime;
    state->linearVelocity = r->v;
    state->angularVelocity = r->w;
    state->deltaPosition = b3Vec3_zero;
    state->deltaRotation = b3Quat_identity;
    state->flags &= ~b3_bodyTransientFlags;
    for ( int id = body->headShapeId; id != B3_NULL_INDEX; id = world->shapes.data[id].nextShapeId )
    {
        b3Shape* shape = world->shapes.data + id;
        shape->aabb = b3ComputeFatShapeAABB( shape, sim->transform, B3_SPECULATIVE_DISTANCE );
        if ( world->gpu != NULL && (uint32_t)b3AtomicLoadInt( &world->gpu->boxesStageStep ) == world->gpu->resultStep )
            world->fatAABBs.data[id] = currentBox( world, id );
        else
            world->fatAABBs.data[id] = b3AABB_Inflate( shape->aabb, shape->aabbMargin );
    }
}

void b3GpuSyncBody( b3World* world, int bodyId )
{
    int epoch = world->gpuTouched.gpuEpoch;
    b3AtomicInt* stale = world->gpuTouched.stale + bodyId;
    for ( ;; )
    {
        int cur = b3AtomicLoadInt( stale );
        if ( cur == epoch )
            return;
        if ( cur == -1 )
        {
            pauseThread();
            continue;
        }
        if ( b3AtomicCompareExchangeInt( stale, cur, -1 ) )
            break;
    }
    b3Body* body = world->bodies.data + bodyId;
    const b3GpuPose* result = latestResult( world, bodyId );
    if ( body->id == bodyId && body->setIndex == b3_awakeSet && result != NULL )
        applyResult( world, body, result );
    b3AtomicStoreInt( stale, epoch );
}

void b3GpuSyncTrees( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    while ( b3AtomicCompareExchangeInt( &gpu->treeLock, 0, 1 ) == false ) pauseThread();
    if ( b3AtomicLoadInt( &world->gpuTouched.treesStale ) != 0 )
    {
        b3BroadPhase* bp = &world->broadPhase;
        const GpuAabb* boxes = ensureBoxesStaged( world );
        int count = boxes != NULL ? b3MinInt( world->shapes.count, gpu->boxesStageCap ) : 0;
        for ( int id = 0; id < count; ++id )
        {
            if ( boxes[id].moved <= gpu->treeStep && gpu->treeDue[id] == 0 )
                continue;
            gpu->treeDue[id] = 0;
            const b3Shape* shape = world->shapes.data + id;
            if ( shape->id != id || shape->proxyKey == B3_NULL_INDEX || B3_PROXY_TYPE( shape->proxyKey ) == b3_staticBody )
                continue;
            b3AABB box = currentBox( world, id );
            world->fatAABBs.data[id] = box;
            b3AABB known = b3DynamicTree_GetAABB( bp->trees + B3_PROXY_TYPE( shape->proxyKey ), B3_PROXY_ID( shape->proxyKey ) );
            if ( b3AABB_Contains( known, box ) == false )
                b3BroadPhase_MarkProxyMoved( bp, shape->proxyKey, box );
        }
        gpu->treeStep = gpu->resultStep + 1;
        b3DynamicTree_Refit( bp->trees + b3_kinematicBody );
        b3DynamicTree_Refit( bp->trees + b3_dynamicBody );
        b3AtomicStoreInt( &world->gpuTouched.treesStale, 0 );
    }
    b3AtomicStoreInt( &gpu->treeLock, 0 );
}

static void syncBodies( b3World* world )
{
    if ( world->gpuTouched.stale == NULL ) return;
    const b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    for ( int i = 0; i < awakeSet->bodySims.count; ++i )
        B3_GPU_SYNC_BODY( world, awakeSet->bodySims.data[i].bodyId );
}

void b3GpuSyncAll( b3World* world )
{
    if ( world->gpu != NULL )
    {
        syncBodies( world );
        B3_GPU_SYNC_TREES( world );
    }
}

void b3GpuWriteMoveEvents( b3World* world )
{
    world->gpuTouched.eventsDue = false;
    const b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    b3Array_Resize( world->bodyMoveEvents, awakeSet->bodySims.count );
    int count = 0;
    for ( int i = 0; i < awakeSet->bodySims.count; ++i )
    {
        int id = awakeSet->bodySims.data[i].bodyId;
        const b3GpuPose* r = findResult( world, id );
        if ( r == NULL ) continue;
        b3Body* body = world->bodies.data + id;
        body->bodyMoveIndex = count;
        world->bodyMoveEvents.data[count++] = ( b3BodyMoveEvent ){
            .userData = body->userData,
            .transform = { r->p, r->q },
            .bodyId = { id + 1, world->worldId, body->generation },
        };
    }
    world->bodyMoveEvents.count = count;
}

// --- On & Off the GPU ---

static int countAwakeContacts( const b3World* world, int* jointCount )
{
    int contactCount = b3GetSolverSet( (b3World*)world, b3_awakeSet )->contactIndices.count;
    *jointCount = 0;
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        const b3GraphColor* color = world->constraintGraph.colors + i;
        contactCount += color->convexContacts.count + color->contacts.count;
        *jointCount += color->jointSims.count;
    }
    return contactCount;
}

static void removeConvexContactsForGpu( b3World* world )
{
    b3Contact* contacts = world->contacts.data;
    int slotCount = world->contacts.count;
    if ( slotCount == 0 ) return;
    const uint8_t* kinds = world->gpu->shapeKinds;
    int removed = 0;
    uint8_t* gone = b3AllocZero( (size_t)slotCount );
    for ( int i = 0; i < slotCount; ++i )
    {
        b3Contact* c = contacts + i;
        if ( c->contactId == i && c->setIndex == b3_awakeSet &&
             kinds[c->shapeIdA] == KIND_CONVEX && kinds[c->shapeIdB] == KIND_CONVEX )
        {
            gone[i] = 1;
            removed += 1;
            if ( c->colorIndex != B3_NULL_INDEX && c->colorIndex != B3_OVERFLOW_INDEX )
            {
                b3BitSet* bodies = &world->constraintGraph.colors[c->colorIndex].bodySet;
                b3ClearBit( bodies, (uint32_t)c->edges[0].bodyId );
                b3ClearBit( bodies, (uint32_t)c->edges[1].bodyId );
            }
            b3ResizeContactManifolds( world, c, 0 );
            c->contactId = B3_NULL_INDEX;
            c->setIndex = B3_NULL_INDEX;
            c->colorIndex = B3_NULL_INDEX;
            c->localIndex = B3_NULL_INDEX;
            c->islandId = B3_NULL_INDEX;
            c->islandIndex = B3_NULL_INDEX;
            b3FreeId( &world->contactIdPool, i );
        }
    }
    if ( removed == 0 )
    {
        b3Free( gone, (size_t)slotCount );
        return;
    }
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        b3GraphColor* color = world->constraintGraph.colors + i;
        int kept = 0;
        for ( int j = 0; j < color->convexContacts.count; ++j )
        {
            int id = color->convexContacts.data[j];
            if ( gone[id] == 0 ) { contacts[id].localIndex = kept; color->convexContacts.data[kept++] = id; }
        }
        color->convexContacts.count = kept;
        kept = 0;
        for ( int j = 0; j < color->contacts.count; ++j )
        {
            b3ContactSpec spec = color->contacts.data[j];
            if ( gone[spec.contactId] == 0 ) { contacts[spec.contactId].localIndex = kept; color->contacts.data[kept++] = spec; }
        }
        color->contacts.count = kept;
    }
    b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    int keptIdx = 0;
    for ( int i = 0; i < awakeSet->contactIndices.count; ++i )
    {
        int id = awakeSet->contactIndices.data[i];
        if ( gone[id] == 0 ) { contacts[id].localIndex = keptIdx; awakeSet->contactIndices.data[keptIdx++] = id; }
    }
    awakeSet->contactIndices.count = keptIdx;
    for ( int i = 0; i < awakeSet->islandSims.count; ++i )
    {
        b3Island* island = world->islands.data + awakeSet->islandSims.data[i].islandId;
        int kept = 0;
        for ( int j = 0; j < island->contacts.count; ++j )
        {
            b3ContactLink link = island->contacts.data[j];
            if ( gone[link.contactId] == 0 ) { contacts[link.contactId].islandIndex = kept; island->contacts.data[kept++] = link; }
        }
        island->constraintRemoveCount += island->contacts.count - kept;
        island->contacts.count = kept;
    }
    for ( int i = 0; i < world->bodies.count; ++i )
    {
        world->bodies.data[i].headContactKey = B3_NULL_INDEX;
        world->bodies.data[i].contactCount = 0;
    }
    b3ClearSet( &world->broadPhase.pairSet );
    for ( int i = 0; i < slotCount; ++i )
    {
        b3Contact* c = contacts + i;
        if ( c->contactId != i ) continue;
        b3AddKey( &world->broadPhase.pairSet, b3ShapePairKey( c->shapeIdA, c->shapeIdB, c->childIndex ) );
        for ( int side = 0; side < 2; ++side )
        {
            b3Body* body = world->bodies.data + c->edges[side].bodyId;
            int key = ( i << 1 ) | side;
            c->edges[side].prevKey = B3_NULL_INDEX;
            c->edges[side].nextKey = body->headContactKey;
            if ( body->headContactKey != B3_NULL_INDEX )
                contacts[body->headContactKey >> 1].edges[body->headContactKey & 1].prevKey = key;
            body->headContactKey = key;
            body->contactCount += 1;
        }
    }
    b3Free( gone, (size_t)slotCount );
}

static bool enter( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    memset( world->gpuTouched.bodies, 1, (size_t)world->bodies.count );
    memset( gpu->props, 0xFF, (size_t)world->bodies.count * sizeof( GpuBodyProps ) );
    memset( world->gpuTouched.shapes, b3_gpuTouchShape | b3_gpuTouchBounds | b3_gpuNewShape, (size_t)world->shapes.count );
    memset( gpu->listed, 0, (size_t)gpu->bodyCapacity );
    memset( gpu->treeDue, 0, (size_t)gpu->shapeCapacity );
    gpu->awakeChanged = true;
    gpu->restingCount = 0;
    gpu->movingCount = 0;
    gpu->restfulCount = 0;
    gpu->frozenCount = 0;
    gpu->frozenDirty = true;
    gpu->thawAll = false;
    gpu->thawBoxCount = 0u;
    gpu->staticNodesUploaded = false;
    gpu->cellSize = 0.0f;
    gpu->warmCurr = 0;
    gpu->warmCleared[0] = false;
    gpu->warmCleared[1] = false;
    gpu->warmWritten[0] = 0;
    gpu->warmWritten[1] = 0;
    gpu->lastContacts = 0;
    gpu->lastMaxQueue = 0;
    gpu->lastAwakeCount = 0;
    gpu->lastCpuContacts = 0;
    gpu->resultStep = 0;
    gpu->treeStep = 0;

    if ( gpu->hulls != NULL )
    {
        memset( gpu->hulls, 0, (size_t)gpu->hullTableSize * sizeof( HullEntry ) );
        memset( gpu->hullWords, 0, (size_t)gpu->hullWordCount * 4 );
    }
    gpu->hullCount = 0;
    gpu->hullWordCount = 0;
    gpu->hullWordsUploaded = 0;
    gpu->restitution = false;
    gpu->findAll = true;
    gpu->justEntered = true;
    gpu->woke = false;
    gpu->enteredStep = gpu->step;
    b3AtomicStoreInt( &gpu->resultsStageStep[0], 0 );
    b3AtomicStoreInt( &gpu->resultsStageStep[1], 0 );
    gpu->resultsSlotStep[0] = 0;
    gpu->resultsSlotStep[1] = 0;
    b3AtomicStoreInt( &gpu->boxesStageStep, 0 );
    gpu->listOpen = false;
    gpu->wakeCount = 0;
    world->splitIslandId = B3_NULL_INDEX;
    gpu->active = true;
    removeConvexContactsForGpu( world );
    gpu->constraintCapacity = b3MaxInt( gpu->constraintCapacity, CONTACTS_PER_BODY * gpu->bodyCapacity + 4096 );
    return true;
}

static void findAllOnCpu( b3World* world )
{
    for ( int i = 0; i < world->shapes.count; ++i )
    {
        const b3Shape* shape = world->shapes.data + i;
        if ( shape->id == i && shape->proxyKey != B3_NULL_INDEX && B3_PROXY_TYPE( shape->proxyKey ) != b3_staticBody &&
             world->bodies.data[shape->bodyId].setIndex == b3_awakeSet )
            b3BroadPhase_MarkProxyMovedSerial( &world->broadPhase, shape->proxyKey );
    }
}

static void findWokenOnCpu( b3World* world )
{
    uint8_t* touched = world->gpuTouched.shapes;
    for ( int i = 0; i < world->shapes.count; ++i )
    {
        if ( ( touched[i] & SHAPE_WOKE ) == 0 ) continue;
        touched[i] &= (uint8_t)( 0xFFu ^ SHAPE_WOKE );
        const b3Shape* shape = world->shapes.data + i;
        if ( shape->id == i && shape->proxyKey != B3_NULL_INDEX && B3_PROXY_TYPE( shape->proxyKey ) != b3_staticBody &&
             world->bodies.data[shape->bodyId].setIndex == b3_awakeSet )
            b3BroadPhase_MarkProxyMovedSerial( &world->broadPhase, shape->proxyKey );
    }
    world->gpu->shapesWoke = false;
}

static void giveUp( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu->lost == false )
        b3Log( "GPU physics: the device was lost or is out of memory, going on on the CPU" );
    gpu->lost = true;
    if ( gpu->active )
    {
        gpu->active = false;
        syncBodies( world );
        gpu->cpuFindsAll = true;
    }
}

static void bindWorld( b3GpuWorld* gpu, int paramsSlot )
{
    GpuDevice* d = gpu->device;
    GpuBuffer params = gpu->params;
    params.address += (uint64_t)paramsSlot * 256;
    gpuBindParams( d, &params );
    const GpuBuffer* buffers[25] = {
        &gpu->bodies, &gpu->states, &gpu->masses, &gpu->bodyProps,
        &gpu->shapes, &gpu->shapeMats, &gpu->aabbs, NULL,
        &gpu->contactData, NULL, NULL, &gpu->lists,
        &gpu->counters,
        [16] = &gpu->warm[1 - gpu->warmCurr],  // u16 = warmPrev
        &gpu->warm[gpu->warmCurr],              // u17 = warmCurr
        &gpu->grid, &gpu->frozenGrid,
        &gpu->solverStates, &gpu->intraContacts, &gpu->boundaryDelta, &gpu->tileMap,
        &gpu->warmSlots[gpu->warmCurr],         // u24 = warmSlotsOut
    };
    for ( int i = 0; i < 25; ++i )
    {
        if ( buffers[i] != NULL && buffers[i]->resource != NULL )
            gpuBindStorage( d, i, buffers[i] );
    }
}

static uint32_t groupsOf( uint32_t count ) { return ( count + 63u ) / 64u; }
static uint32_t groupsOf256( uint32_t count ) { return ( count + 255u ) / 256u; }

static void clearBuffer( GpuDevice* d, const GpuBuffer* buffer, uint32_t words )
{
    if ( words == 0 ) return;
    gpuBindStorage( d, 14, buffer );
    gpuPush( d, words, 0, 0, 0 );
    gpuDispatch( d, KERNEL_clearWords, groupsOf( ( words + 15u ) / 16u ) );
}

// 3-level Blelloch exclusive prefix sum over grid[0 .. count). Supports up to 16M elements!
static void dispatchBlellochScan( GpuDevice* d, uint32_t count )
{
    if ( count == 0 ) return;
    uint32_t b1 = groupsOf256( count );
    uint32_t l1 = scanAuxStart( count );
    if ( b1 == 1u )
    {
        gpuPush( d, count, 0u, 0xFFFFFFFFu, 0u );
        gpuDispatch( d, KERNEL_scanBlocks, 1u );
        gpuBarrier( d );
        return;
    }
    uint32_t b2 = groupsOf256( b1 );
    uint32_t l2 = l1 + scanAuxStart( b1 );
    gpuPush( d, count, 0u, l1, 0u );
    gpuDispatch( d, KERNEL_scanBlocks, b1 );
    gpuBarrier( d );

    if ( b2 == 1u )
    {
        gpuPush( d, b1, l1, 0xFFFFFFFFu, 0u );
        gpuDispatch( d, KERNEL_scanBlocks, 1u );
        gpuBarrier( d );
    }
    else
    {
        gpuPush( d, b1, l1, l2, 0u );
        gpuDispatch( d, KERNEL_scanBlocks, b2 );
        gpuBarrier( d );
        gpuPush( d, b2, l2, 0xFFFFFFFFu, 0u );
        gpuDispatch( d, KERNEL_scanBlocks, 1u );
        gpuBarrier( d );
        gpuPush( d, b1, l1, l2, 0u );
        gpuDispatch( d, KERNEL_addBlockOffsets, b2 );
        gpuBarrier( d );
    }
    gpuPush( d, count, 0u, l1, 0u );
    gpuDispatch( d, KERNEL_addBlockOffsets, b1 );
    gpuBarrier( d );
}

void b3GpuLeave( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu == NULL || gpu->active == false ) return;
    b3GpuSyncAll( world );
    B3_GPU_WRITE_MOVE_EVENTS( world );
    gpu->active = false;
    gpu->cpuFindsAll = true;
}

void b3GpuBringContacts( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu != NULL && gpu->active )
    {
        b3GpuLeave( world );
        gpu->cpuUntil = gpu->step + STEPS_ON_CPU;
    }
}

void b3GpuAddCounters( const b3World* world, b3Counters* counters )
{
    const b3GpuWorld* gpu = world->gpu;
    if ( gpu != NULL && gpu->active )
    {
        counters->contactCount += gpu->stats.solved;
        counters->awakeContactCount += gpu->stats.solved;
    }
}

void b3GpuForget( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu != NULL )
    {
        gpu->active = false;
        gpu->stats.active = false;
        gpu->listOpen = false;
        gpu->justEntered = false;
        gpu->woke = false;
        gpu->shapesWoke = false;
        gpu->motionCount = 0;
        gpu->wakeCount = 0;
        gpu->hitCount = 0;
        gpu->fastCount = 0;
        gpu->resultStep = 0;
        gpu->enteredStep = 0;
        gpu->treeStep = 0;
        gpu->lastContacts = 0;
        gpu->lastMaxQueue = 0;
        gpu->lastAwakeCount = 0;
        gpu->lastCpuContacts = 0;
        gpu->frozenCount = 0;
        gpu->restingCount = 0;
        gpu->movingCount = 0;
        gpu->restfulCount = 0;
        b3AtomicStoreInt( &gpu->resultsStageStep[0], 0 );
        b3AtomicStoreInt( &gpu->resultsStageStep[1], 0 );
        gpu->resultsSlotStep[0] = 0;
        gpu->resultsSlotStep[1] = 0;
        b3AtomicStoreInt( &gpu->boxesStageStep, 0 );
        reserveBodies( world, world->bodies.count );
        reserveShapes( world, world->shapes.count );
        world->gpuTouched.gpuEpoch = 1;
        for ( int i = 0; i < gpu->bodyCapacity; ++i )
            world->gpuTouched.stale[i].value = 1;
        b3AtomicStoreInt( &world->gpuTouched.treesStale, 0 );
        world->gpuTouched.eventsDue = false;
        gpu->cpuFindsAll = false;
    }
}

bool b3GpuIsActive( const b3World* world ) { return world->gpu != NULL && world->gpu->active; }
bool b3GpuIsStepping( const b3World* world ) { return world->gpu != NULL && world->gpu->stepping; }
bool b3GpuLeavesPairs( const b3World* world ) { return world->gpu->kindCounts[KIND_FIXED] > 0; }

int b3GpuDropPairs( const b3World* world, int* shapeIds, int pairCount )
{
    const uint8_t* kinds = world->gpu->shapeKinds;
    int kept = 0;
    for ( int i = 0; i < pairCount; ++i )
    {
        int a = shapeIds[2 * i], b = shapeIds[2 * i + 1];
        if ( kinds[a] != KIND_CONVEX || kinds[b] != KIND_CONVEX )
        {
            shapeIds[2 * kept] = a;
            shapeIds[2 * kept + 1] = b;
            kept += 1;
        }
    }
    return kept;
}

static bool mayRest( const b3World* world, uint32_t step )
{
    const b3GpuWorld* gpu = world->gpu;
    return world->enableSleep && step >= gpu->nextRest && step % 16 == 0 && gpu->restingCount > 0 &&
           gpu->movingCount <= gpu->restingCount / 20;
}
static bool wantsRest( const b3World* world )
{
    const b3GpuWorld* gpu = world->gpu;
    return mayRest( world, gpu->step ) && gpu->restfulCount >= b3GetSolverSet( (b3World*)world, b3_awakeSet )->bodySims.count / 2;
}

static void sleepRestful( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    int before = awakeSet->bodySims.count;
    int count = awakeSet->islandSims.count;
    int* ids = b3Alloc( (size_t)b3MaxInt( count, 1 ) * sizeof( int ) );
    for ( int i = 0; i < count; ++i ) ids[i] = awakeSet->islandSims.data[i].islandId;
    for ( int i = 0; i < count; ++i )
        if ( world->islands.data[ids[i]].constraintRemoveCount > 0 )
            b3SplitIsland( world, ids[i] );
    b3Free( ids, (size_t)b3MaxInt( count, 1 ) * sizeof( int ) );
    awakeSet = b3GetSolverSet( world, b3_awakeSet );
    for ( int i = awakeSet->islandSims.count - 1; i >= 0; --i )
    {
        const b3Island* island = world->islands.data + awakeSet->islandSims.data[i].islandId;
        bool rests = true;
        for ( int j = 0; j < island->bodies.count && rests; ++j )
            rests = world->bodies.data[island->bodies.data[j]].sleepTime >= B3_TIME_TO_SLEEP;
        if ( rests )
        {
            b3TrySleepIsland( world, island->islandId );
            awakeSet = b3GetSolverSet( world, b3_awakeSet );
        }
    }
    bool helped = awakeSet->bodySims.count <= before * 3 / 4;
    gpu->restSteps = (uint32_t)( helped ? 0 : b3ClampInt( 2 * (int)gpu->restSteps, (int)LEAST_STEPS_BETWEEN_RESTS, (int)MOST_STEPS_BETWEEN_RESTS ) );
    gpu->nextRest = gpu->step + gpu->restSteps;
}

static void prepareBuffers( b3World* world );
static bool belongsOnGpu( b3World* world, const b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    int jointCount;
    int contactCount = countAwakeContacts( world, &jointCount );
    if ( gpu->lost || ( context->dt > 0.0f ) == false || b3GetSolverSet( world, b3_awakeSet )->bodySims.count == 0 ||
         jointCount > 0 || world->preSolveFcn != NULL || world->customFilterFcn != NULL ||
         world->frictionCallback != b3DefaultFrictionCallback ||
         world->restitutionCallback != b3DefaultRestitutionCallback )
        return false;
    if ( gpu->active )
    {
        FOR_TOUCHED( world->gpuTouched.shapes, world->shapes.count, id )
        {
            if ( ( world->gpuTouched.shapes[id] & b3_gpuTouchShape ) != 0 )
            {
                noteShape( world, id );
                const b3Shape* shape = world->shapes.data + id;
                if ( shape->id == id && shape->proxyKey != B3_NULL_INDEX && isConvex( shape->type ) == false )
                    world->gpuTouched.bodies[shape->bodyId] = 1;
            }
        }
        return gpu->kindCounts[KIND_CPU] == 0;
    }
    if ( contactCount < gpu->minContacts || gpu->step < gpu->cpuUntil )
        return false;
    memset( gpu->kindCounts, 0, sizeof( gpu->kindCounts ) );
    gpu->kindCounts[KIND_NONE] = gpu->shapeCapacity;
    memset( gpu->shapeKinds, KIND_NONE, (size_t)gpu->shapeCapacity );
    for ( int i = 0; i < world->shapes.count; ++i ) noteShape( world, i );
    if ( gpu->kindCounts[KIND_CPU] > 0 )
    {
        gpu->cpuUntil = gpu->step + STEPS_ON_CPU;
        return false;
    }
    return true;
}

void b3GpuPlanStep( b3World* world, b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu == NULL ) return;
    lap( gpu, "between steps" );
    gpu->step += 1;
    gpu->stepping = false;
    gpu->stats.active = false;
    gpu->motionCount = 0;
    gpu->hitCount = 0;
    world->gpuTouched.eventsDue = false;

    const uint32_t* wakes = gpu->wakesOut.mapped;
    for ( int i = 0; i < gpu->wakeCount; ++i )
    {
        int id = (int)wakes[i];
        if ( id < world->bodies.count && world->bodies.data[id].id == id && world->bodies.data[id].setIndex >= b3_firstSleepingSet )
            b3WakeSolverSet( world, world->bodies.data[id].setIndex );
    }
    gpu->wakeCount = 0;

    lap( gpu, "wake" );
    if ( gpu->active && wantsRest( world ) )
    {
        b3GpuLeave( world );
        B3_GPU_SYNC_TREES( world );
        sleepRestful( world );
    }
    if ( belongsOnGpu( world, context ) == false )
    {
        b3GpuLeave( world );
        B3_GPU_SYNC_TREES( world );
        if ( gpu->cpuFindsAll ) { gpu->cpuFindsAll = false; findAllOnCpu( world ); }
        if ( gpu->shapesWoke ) findWokenOnCpu( world );
        if ( gpu->prepared == false && gpu->lost == false ) prepareBuffers( world );
        return;
    }
    lap( gpu, "belongs" );
    if ( gpu->kindCounts[KIND_FIXED] > 0 ) B3_GPU_SYNC_TREES( world );
    bool ok = true;
    if ( gpu->active == false )
        ok = enter( world );
    else if ( gpu->woke )
    {
        removeConvexContactsForGpu( world );
        gpu->woke = false;
    }
    if ( ok == false )
    {
        giveUp( world );
        gpu->cpuFindsAll = false;
        findAllOnCpu( world );
    }
    lap( gpu, "plan rest" );
}

static void writeParams( b3World* world, const b3StepContext* context, int slot, GpuParams p )
{
    b3GpuWorld* gpu = world->gpu;
    b3Softness dyn = context->contactSoftness, st = context->staticSoftness;
    p.h = context->h;
    p.invH = context->inv_h;
    p.contactSpeed = world->contactSpeed;
    p.restitutionThreshold = world->restitutionThreshold;
    p.dynamicBias = dyn.massScale * dyn.biasRate;
    p.dynamicMass = dyn.massScale;
    p.dynamicImpulse = dyn.impulseScale;
    p.maxLinearSpeed = context->maxLinearVelocity;
    p.staticBias = st.massScale * st.biasRate;
    p.staticMass = st.massScale;
    p.staticImpulse = st.impulseScale;
    p.maxAngularSpeed = B3_MAX_ROTATION * context->inv_dt;
    p.gravity = world->gravity;
    p.linearSlop = B3_LINEAR_SLOP;
    p.recycleDistance = world->contactRecycleDistance;
    p.hitThreshold = world->hitEventThreshold;
    p.warmStart = world->enableWarmStarting ? 1.0f : 0.0f;
    p.propagateRestitution = world->enableRestitutionPropagation ? 1u : 0u;
    p.listStride = (uint32_t)b3MaxInt( gpu->constraintCapacity, b3MaxInt( gpu->shapeCapacity, gpu->bodyCapacity ) );
    p.step = gpu->step;
    p.findAll = gpu->findAll ? 1u : 0u;
    p.cellSize = gpu->cellSize > 0.0f ? gpu->cellSize : 1.0f;
    p.invCellSize = 1.0f / p.cellSize;
    p.invDt = context->inv_dt;
    p.gridMask = gridCells( gpu ) - 1u;
    p.frozenGridMask = gridCells( gpu ) - 1u;
    p.warmMask = gpu->warmTableSize - 1u;
    p.constraintCapacity = (uint32_t)gpu->constraintCapacity;
    p.bodyStride = (uint32_t)gpu->bodyCapacity;
    p.shapeStride = (uint32_t)gpu->shapeCapacity;
    p.motionSpeed = gpu->slowestMotion > 0.0f ? gpu->motionSpeed : FLT_MAX;
    p.dt = context->dt;
    p.frozenCount = (uint32_t)gpu->frozenCount;
    p.rules = ( world->enableSleep ? RULE_SLEEP : 0u ) | ( world->enableContinuous ? RULE_CONTINUOUS : 0u );
    p.rules |= world->enableSleep && gpu->neverFreeze == false && gpu->lastCpuContacts == 0 ? RULE_FREEZE : 0u;
    p.rules |= gpu->thawAll ? RULE_THAW_ALL : 0u;
    uint32_t offLarge, total;
    computeListOffsets( gpu, &p.offActiveIds, &p.offSortKeys, &p.offSortIds, &p.offHullQueue, &p.offRoundQueue,
                        &p.offBoxQueue, &p.offBouncyList, &p.offIntraRaw, &p.offBoundaryList, &offLarge, &total );
    memcpy( (uint8_t*)gpu->params.mapped + 256 * slot, &p, sizeof( p ) );
}

static bool reserveAll( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    GpuDevice* d = gpu->device;
    uint64_t bodies = (uint64_t)gpu->bodyCapacity;
    uint64_t shapes = (uint64_t)gpu->shapeCapacity;
    uint64_t constraints = (uint64_t)gpu->constraintCapacity;
    uint32_t gCells = gridCells( gpu );
    uint32_t radixGroups = groupsOf256( (uint32_t)bodies );
    uint32_t maxTiles = ( (uint32_t)bodies + TILE_SIZE - 1u ) / TILE_SIZE;
    uint32_t gNeed = b3MaxInt( (int)scanTotalWords( b3MaxInt( (int)gCells, (int)( 256u * radixGroups ) ) ),
                               (int)( 2u * gCells + 256u ) );
    uint32_t bndColorBase = ( 17u * maxTiles + 255u ) & ~255u;
    gNeed = b3MaxInt( gNeed, (int)( bndColorBase + ( 1u + BND_COLOR_COUNT ) * (uint32_t)bodies + 256u ) );
    uint32_t minWarm = powerOfTwo( (uint32_t)b3MaxInt( 4 * gpu->bodyCapacity, 65536 ) );
    uint32_t wantWarm = powerOfTwo( (uint32_t)b3MaxInt( 8 * gpu->lastContacts, (int)minWarm ) );
    if ( gpu->warmTableSize < minWarm || gpu->lastContacts * 4 > (int)gpu->warmTableSize )
    {
        gpu->warmTableSize = b3MaxInt( (int)gpu->warmTableSize * 2, (int)wantWarm );
        gpu->warmCleared[0] = false;
        gpu->warmCleared[1] = false;
        gpu->warmWritten[0] = 0;
        gpu->warmWritten[1] = 0;
    }

    uint32_t a, b, c, hq, rq, bq, bl, ir, bd, lg, listTotal;
    computeListOffsets( gpu, &a, &b, &c, &hq, &rq, &bq, &bl, &ir, &bd, &lg, &listTotal );

    uint64_t constraintBytes = constraints * SIZE_CONTACT_DATA;
    if ( shapes * sizeof( GpuAabb ) > constraintBytes ) constraintBytes = shapes * sizeof( GpuAabb );

    const struct { GpuBuffer* buf; GpuBufferKind kind; uint64_t size; bool keep; } all[] = {
        { &gpu->bodies, GPU_LOCAL, bodies * SIZE_BODY, true },
        { &gpu->states, GPU_LOCAL, bodies * SIZE_STATE, true },
        { &gpu->masses, GPU_LOCAL, bodies * SIZE_MASS, true },
        { &gpu->bodyProps, GPU_LOCAL, bodies * sizeof( GpuBodyProps ), true },
        { &gpu->awakeBodies, GPU_LOCAL, bodies * 4, true },
        { &gpu->shapes, GPU_LOCAL, shapes * sizeof( GpuShapeGeom ), true },
        { &gpu->shapeMats, GPU_LOCAL, shapes * sizeof( GpuShapeMat ), true },
        { &gpu->aabbs, GPU_LOCAL, shapes * sizeof( GpuAabb ), true },
        { &gpu->contactData, GPU_LOCAL, constraintBytes, false },
        { &gpu->warm[0], GPU_LOCAL, (uint64_t)gpu->warmTableSize * SIZE_WARM_ENTRY, true },
        { &gpu->warm[1], GPU_LOCAL, (uint64_t)gpu->warmTableSize * SIZE_WARM_ENTRY, true },
        { &gpu->warmSlots[0], GPU_LOCAL, constraints * 4, true },
        { &gpu->warmSlots[1], GPU_LOCAL, constraints * 4, true },
        { &gpu->grid, GPU_LOCAL, (uint64_t)gNeed * 4, false },
        { &gpu->frozenGrid, GPU_LOCAL, ( (uint64_t)2 * gCells + shapes + 256 ) * 4, true },
        { &gpu->frozenEntries, GPU_LOCAL, shapes * sizeof( GpuAabb ), true },
        { &gpu->solverStates, GPU_LOCAL, ( 2 * bodies + TILE_SIZE ) * SIZE_STATE, false },
        { &gpu->intraContacts, GPU_LOCAL, (uint64_t)b3MaxInt( (int)( maxTiles * K_LDS_CONTACTS ), (int)shapes + 64 ) * 4, false },
        { &gpu->boundaryDelta, GPU_LOCAL, ( bodies + TILE_SIZE ) * SIZE_BOUNDARY_DELTA, false },
        { &gpu->tileMap, GPU_LOCAL, ( 9 * bodies + 256 ) * 4, true },
        { &gpu->lists, GPU_LOCAL, (uint64_t)listTotal * 4, false },
        { &gpu->counters, GPU_LOCAL, COUNTER_COUNT * 4, false },
        { &gpu->args, GPU_LOCAL, ARGS_COUNT * 16, false },
        { &gpu->params, GPU_UPLOAD, 512, false },
        { &gpu->poseUpload, GPU_UPLOAD, bodies * sizeof( GpuBodyPose ), false },
        { &gpu->propsUpload, GPU_UPLOAD, bodies * sizeof( GpuBodyProps ), false },
        { &gpu->countersOut, GPU_READBACK, COUNTER_COUNT * 4, false },
        { &gpu->results[0], GPU_SHARED, bodies * sizeof( b3GpuPose ), true },
        { &gpu->results[1], GPU_SHARED, bodies * sizeof( b3GpuPose ), true },
        { &gpu->fastOut, GPU_READBACK, bodies * sizeof( GpuFastBody ), false },
        { &gpu->hitsOut, GPU_READBACK, MOST_HITS * sizeof( GpuHit ), false },
        { &gpu->motionsOut, GPU_READBACK, MOST_MOTIONS * sizeof( GpuMotion ), false },
        { &gpu->wakesOut, GPU_READBACK, MOST_WAKES * 4, false },
    };
    bool ok = true;
    for ( int i = 0; ok && i < (int)( sizeof( all ) / sizeof( all[0] ) ); ++i )
        ok = gpuReserve( d, all[i].buf, all[i].kind, all[i].size, all[i].keep );
    return ok;
}

static void prepareBuffers( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    gpu->prepared = true;
    int shapes = world->shapes.count;
    gpu->constraintCapacity = b3MaxInt( gpu->constraintCapacity, b3MaxInt( 2 * gpu->minContacts, CONTACTS_PER_BODY * world->bodies.count + 4096 ) );
    if ( reserveAll( world ) == false ||
         gpuReserve( gpu->device, &gpu->collideUpload, GPU_UPLOAD,
                     (uint64_t)shapes * ( sizeof( GpuShapeUpload ) + sizeof( GpuAabb ) + HULL_BYTES + 4 ) + 4096, false ) == false ||
         gpuReserve( gpu->device, &gpu->hullData, GPU_LOCAL, (uint64_t)b3MaxInt( shapes, 16 ) * HULL_BYTES, false ) == false )
    {
        gpu->lost = true;
    }
}

bool b3GpuBeginStep( b3World* world, b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu == NULL || gpu->active == false ) return false;
    if ( gpu->stats.solved > gpu->constraintCapacity * 3 / 4 || gpu->lastMaxQueue > gpu->constraintCapacity * 2 / 3 )
    {
        int need = gpu->lastMaxQueue + gpu->lastMaxQueue / 2;
        int cap = gpu->constraintCapacity * 2;
        while ( cap < need ) cap *= 2;
        gpu->constraintCapacity = cap;
    }
    if ( reserveAll( world ) == false )
    {
        giveUp( world );
        return false;
    }
    lap( gpu, "pairs, reserve" );
    gpu->stepping = true;
    gpu->stats.active = true;
    gpu->stats.markCount = 0;
    gpu->waitTicks = b3GetTicks();
    b3AtomicStoreInt( &gpu->poseCount, 0 );
    b3AtomicStoreInt( &gpu->propsCount, 0 );
    gatherDirty( world, false );
    int jointCount;
    int awakeContacts = countAwakeContacts( world, &jointCount );
    if ( ( gpu->dirtyCount > 0 || awakeContacts > 0 ) && gpu->resultStep >= gpu->enteredStep && gpu->resultStep > 0 )
    {
        ensureResultsStaged( world, gpu->current );
        ensureResultsStaged( world, 1 - gpu->current );
        ensureBoxesStaged( world );
    }
    int items = gpu->dirtyCount + awakeContacts;
    b3StageParallelFor( world, b3_taskCollide, &packBodiesTask, items, BODY_BLOCK, context );
    lap( gpu, "gather" );
    return true;
}

typedef struct Upload { uint8_t* base; uint64_t at; } Upload;
static uint64_t uploadRoom( Upload* u, uint64_t bytes )
{
    uint64_t at = u->at;
    u->at = ( u->at + bytes + 255 ) & ~(uint64_t)255;
    return at;
}
static void dispatchUpload( GpuDevice* d, GpuKernel kernel, const GpuBuffer* from, uint64_t at, uint32_t count, size_t bytes, uint32_t start )
{
    if ( count > 0 )
    {
        gpuWrote( d, from, at, (uint64_t)count * bytes );
        gpuBindInput( d, 1, from, at );
        gpuPush( d, count, start, 0, 0 );
        gpuDispatch( d, kernel, groupsOf( count ) );
    }
}
static void listAwake( b3World* world, uint32_t* ids, uint32_t count )
{
    const b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    for ( uint32_t i = 0; i < count; ++i ) ids[i] = (uint32_t)awakeSet->bodySims.data[i].bodyId;
    world->gpu->awakeChanged = false;
}

void b3GpuSubmitCollide( b3World* world, b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    GpuDevice* d = gpu->device;
    gpu->stats.pack = b3GetMilliseconds( gpu->waitTicks );
    lap( gpu, "pack" );
    uint64_t submitTicks = b3GetTicks();

    uint8_t* shapeBytes = world->gpuTouched.shapes;
    int shapeCount = 0, boundsCount = 0;
    FOR_TOUCHED( shapeBytes, world->shapes.count, id )
    {
        shapeCount += ( shapeBytes[id] & b3_gpuTouchShape ) != 0 ? 1 : 0;
        boundsCount += ( shapeBytes[id] & b3_gpuTouchBounds ) != 0 ? 1 : 0;
    }

    const b3DynamicTree* staticTree = world->broadPhase.trees + b3_staticBody;
    uint32_t awakeBodyCount = (uint32_t)b3GetSolverSet( world, b3_awakeSet )->bodySims.count;
    bool awakeDirty = gpu->awakeChanged || awakeBodyCount != gpu->lastAwakeCount;
    uint32_t awakeUpload = awakeDirty ? awakeBodyCount : 0u;
    uint64_t fixedRoom = 256 * 8 + (uint64_t)shapeCount * sizeof( GpuShapeUpload ) + (uint64_t)boundsCount * sizeof( GpuAabb ) +
                         64 * sizeof( GpuAabb ) + (uint64_t)awakeUpload * 4 + (uint64_t)staticTree->nodeEnd * sizeof( b3TreeNode );
    GpuShapeUpload* shapes = b3Alloc( (size_t)b3MaxInt( shapeCount, 1 ) * sizeof( GpuShapeUpload ) );
    int n = 0;
    FOR_TOUCHED( shapeBytes, world->shapes.count, id )
    {
        if ( ( shapeBytes[id] & b3_gpuTouchShape ) != 0 )
            shapes[n++] = makeShape( world, id, ( shapeBytes[id] & b3_gpuNewShape ) != 0 );
    }
    uint32_t newWords = gpu->hullWordCount - gpu->hullWordsUploaded;
    uint64_t oldStaticSize = gpu->staticNodes.size;
    bool ok = gpuReserve( d, &gpu->collideUpload, GPU_UPLOAD, fixedRoom + (uint64_t)newWords * 4, false ) &&
              gpuReserve( d, &gpu->hullData, GPU_LOCAL, (uint64_t)b3MaxInt( (int)gpu->hullWordCount, 16 ) * 4, true ) &&
              gpuReserve( d, &gpu->staticNodes, GPU_LOCAL, (uint64_t)b3MaxInt( staticTree->nodeEnd, 2 ) * sizeof( b3TreeNode ), false );
    if ( gpu->staticNodes.size != oldStaticSize )
        gpu->staticNodesUploaded = false;
    if ( ok == false )
    {
        b3Free( shapes, (size_t)b3MaxInt( shapeCount, 1 ) * sizeof( GpuShapeUpload ) );
        giveUp( world );
        return;
    }
    Upload up = { gpu->collideUpload.mapped, 0 };
    uint64_t shapesAt = uploadRoom( &up, (uint64_t)shapeCount * sizeof( GpuShapeUpload ) );
    memcpy( up.base + shapesAt, shapes, (size_t)shapeCount * sizeof( GpuShapeUpload ) );
    b3Free( shapes, (size_t)b3MaxInt( shapeCount, 1 ) * sizeof( GpuShapeUpload ) );

    uint64_t awakeAt = uploadRoom( &up, (uint64_t)awakeUpload * 4 );
    listAwake( world, (uint32_t*)( up.base + awakeAt ), awakeUpload );
    if ( awakeDirty )
        gpu->lastAwakeCount = awakeBodyCount;

    uint64_t boundsAt = uploadRoom( &up, (uint64_t)boundsCount * sizeof( GpuAabb ) );
    bool staticChanged = false;
    bool shapeRemoved = false;
    uint32_t sizes[256] = { 0 };
    if ( boundsCount > 0 )
        b3AtomicStoreInt( &gpu->boxesStageStep, 0 );
    n = 0;
    FOR_TOUCHED( shapeBytes, world->shapes.count, id )
    {
        if ( ( shapeBytes[id] & b3_gpuTouchBounds ) != 0 )
        {
            const b3Shape* shape = world->shapes.data + id;
            bool there = shape->id == id && shape->proxyKey != B3_NULL_INDEX;
            bool isStatic = there && B3_PROXY_TYPE( shape->proxyKey ) == b3_staticBody;
            if ( !there )
                shapeRemoved = true;
            if ( !there || isStatic || gpu->shapeStatic[id] != 0 )
                addThawBox( gpu, world->fatAABBs.data[id] );
            staticChanged = staticChanged || isStatic || gpu->shapeStatic[id] != 0;
            gpu->shapeStatic[id] = isStatic ? 1 : 0;
            GpuAabb aabb = { .lower = { FLT_MAX, FLT_MAX, FLT_MAX }, .id = (uint32_t)id,
                             .upper = { -FLT_MAX, -FLT_MAX, -FLT_MAX }, .moved = gpu->step };
            if ( there )
            {
                aabb.lower = world->fatAABBs.data[id].lowerBound;
                aabb.upper = world->fatAABBs.data[id].upperBound;
            }
            if ( gpu->shapeKinds[id] == KIND_CONVEX && isStatic == false )
                sizes[bucketOf( world->fatAABBs.data + id, there ? shape->aabbMargin : 0.0f )] += 1;
            memcpy( up.base + boundsAt + (uint64_t)n * sizeof( aabb ), &aabb, sizeof( aabb ) );
            n += 1;
        }
        shapeBytes[id] = 0;
    }
    if ( staticChanged || shapeRemoved )
    {
        gpu->frozenDirty = true;
        gpu->awakeChanged = true;
    }
    uint64_t thawBoxesAt = uploadRoom( &up, 64 * sizeof( GpuAabb ) );
    if ( gpu->thawAll == false && gpu->thawBoxCount > 0u )
        memcpy( up.base + thawBoxesAt, gpu->thawBoxes, (size_t)gpu->thawBoxCount * sizeof( GpuAabb ) );
    if ( gpu->cellSize == 0.0f ) gpu->cellSize = findCellSize( sizes );
    gpu->shapesWoke = false;

    uint64_t hullsAt = uploadRoom( &up, (uint64_t)newWords * 4 );
    memcpy( up.base + hullsAt, gpu->hullWords + gpu->hullWordsUploaded, (size_t)newWords * 4 );
    uint32_t nodeWords = ( staticChanged || !gpu->staticNodesUploaded ) && staticTree->nodeEnd > 0
                             ? (uint32_t)staticTree->nodeEnd * 8u : 0u;
    uint64_t nodesAt = uploadRoom( &up, (uint64_t)nodeWords * 4 );
    if ( nodeWords > 0 )
    {
        memcpy( up.base + nodesAt, staticTree->nodes, (size_t)nodeWords * 4 );
        gpu->staticNodesUploaded = true;
    }

    uint32_t oA, oK, oI, oHQ, oRQ, oBQ, oBL, oIR, oBD, offLarge, oTot;
    computeListOffsets( gpu, &oA, &oK, &oI, &oHQ, &oRQ, &oBQ, &oBL, &oIR, &oBD, &offLarge, &oTot );

    GpuParams params = { 0 };
    writeParams( world, context, 0, params );

    float paceMs = gpu->paceMs > 0.0f ? gpu->paceMs - b3GetMilliseconds( gpu->paceTicks ) : 0.0f;
    gpuPace( d, paceMs );
    gpu->paced = paceMs > 0.0f || gpuIsShared( d );
    gpuBegin( d );
    bindWorld( gpu, 0 );

    gpuPush( d, COUNTER_COUNT, 0, 0, 0 );
    gpuDispatch( d, KERNEL_clearCounters, groupsOf( COUNTER_COUNT ) );
    if ( gpu->justEntered )
    {
        clearBuffer( d, &gpu->bodies, (uint32_t)( (uint64_t)gpu->bodyCapacity * SIZE_BODY / 4u ) );
        clearBuffer( d, &gpu->states, (uint32_t)( (uint64_t)gpu->bodyCapacity * SIZE_STATE / 4u ) );
        clearBuffer( d, &gpu->masses, (uint32_t)( (uint64_t)gpu->bodyCapacity * SIZE_MASS / 4u ) );
        clearBuffer( d, &gpu->bodyProps, (uint32_t)( (uint64_t)gpu->bodyCapacity * sizeof( GpuBodyProps ) / 4u ) );
        clearBuffer( d, &gpu->tileMap, (uint32_t)gpu->bodyCapacity );
        clearBuffer( d, &gpu->shapes, (uint32_t)( (uint64_t)gpu->shapeCapacity * sizeof( GpuShapeGeom ) / 4u ) );
        clearBuffer( d, &gpu->shapeMats, (uint32_t)( (uint64_t)gpu->shapeCapacity * sizeof( GpuShapeMat ) / 4u ) );
        clearBuffer( d, &gpu->aabbs, (uint32_t)( (uint64_t)gpu->shapeCapacity * sizeof( GpuAabb ) / 4u ) );
        clearBuffer( d, &gpu->results[0], (uint32_t)( (uint64_t)gpu->bodyCapacity * sizeof( b3GpuPose ) / 4u ) );
        clearBuffer( d, &gpu->results[1], (uint32_t)( (uint64_t)gpu->bodyCapacity * sizeof( b3GpuPose ) / 4u ) );
        gpuBarrier( d );
        gpuBarrierToShared( d, &gpu->results[gpu->current] );
        gpu->justEntered = false;
    }
    // Sparse O(contacts) warm-table clear (full clear only on enter/resize).
    if ( !gpu->warmCleared[1 - gpu->warmCurr] )
    {
        gpuPush( d, gpu->warmTableSize, 0, 0, 0 );
        gpuBindStorage( d, 17, &gpu->warm[1 - gpu->warmCurr] );
        gpuDispatch( d, KERNEL_clearWarmTable, groupsOf( gpu->warmTableSize ) );
        gpuBindStorage( d, 17, &gpu->warm[gpu->warmCurr] );
        gpu->warmCleared[1 - gpu->warmCurr] = true;
    }
    if ( !gpu->warmCleared[gpu->warmCurr] )
    {
        gpuPush( d, gpu->warmTableSize, 0, 0, 0 );
        gpuDispatch( d, KERNEL_clearWarmTable, groupsOf( gpu->warmTableSize ) );
        gpu->warmCleared[gpu->warmCurr] = true;
    }
    else if ( gpu->warmWritten[gpu->warmCurr] > 0 )
    {
        gpuBindStorage( d, 14, &gpu->warmSlots[gpu->warmCurr] );
        gpuPush( d, gpu->warmWritten[gpu->warmCurr], 0, 0, 0 );
        gpuDispatch( d, KERNEL_clearWarmSlots, groupsOf( gpu->warmWritten[gpu->warmCurr] ) );
    }
    gpu->warmWritten[gpu->warmCurr] = 0;

    gpuBindStorage( d, 14, &gpu->hullData );
    dispatchUpload( d, KERNEL_uploadWords, &gpu->collideUpload, hullsAt, newWords, 4, gpu->hullWordsUploaded );
    gpu->hullWordsUploaded = gpu->hullWordCount;
    gpuBindStorage( d, 14, &gpu->staticNodes );
    dispatchUpload( d, KERNEL_uploadWords, &gpu->collideUpload, nodesAt, nodeWords, 4, 0 );
    gpuBindStorage( d, 14, &gpu->awakeBodies );
    dispatchUpload( d, KERNEL_uploadWords, &gpu->collideUpload, awakeAt, awakeUpload, 4, 0 );
    dispatchUpload( d, KERNEL_uploadBodyProps, &gpu->propsUpload, 0, (uint32_t)b3AtomicLoadInt( &gpu->propsCount ), sizeof( GpuBodyProps ), 0 );
    dispatchUpload( d, KERNEL_uploadShapes, &gpu->collideUpload, shapesAt, (uint32_t)shapeCount, sizeof( GpuShapeUpload ), 0 );
    dispatchUpload( d, KERNEL_uploadAabbs, &gpu->collideUpload, boundsAt, (uint32_t)boundsCount, sizeof( GpuAabb ), 0 );
    gpuBarrier( d );
    dispatchUpload( d, KERNEL_uploadBodyPoses, &gpu->poseUpload, 0, (uint32_t)b3AtomicLoadInt( &gpu->poseCount ), sizeof( GpuBodyPose ), 0 );
    if ( newWords > 0 ) gpuBarrierToInput( d, &gpu->hullData );
    if ( nodeWords > 0 ) gpuBarrierToInput( d, &gpu->staticNodes );
    gpuBarrier( d );
    gpuMark( d, "upload" );
    gpuCut( d );

    // 1. Active-only freeze decision (writes final zero-velocity pose on transition to resultsOut)
    if ( gpu->thawAll == false && gpu->thawBoxCount > 0u )
        gpuWrote( d, &gpu->collideUpload, thawBoxesAt, (uint64_t)gpu->thawBoxCount * sizeof( GpuAabb ) );
    gpuBindInput( d, 1, &gpu->collideUpload, ( gpu->thawAll == false && gpu->thawBoxCount > 0u ) ? thawBoxesAt : 0 );
    gpuBindStorage( d, 13, &gpu->awakeBodies );
    gpuBindStorage( d, 14, &gpu->results[1 - gpu->current] );
    gpuPush( d, awakeBodyCount, gpu->thawAll ? 0u : gpu->thawBoxCount, 0, 0 );
    gpuDispatch( d, KERNEL_freezeBodies, groupsOf( awakeBodyCount ) );
    gpuBarrier( d );
    gpuMark( d, "freeze" );

    // 2. Deterministic Blelloch-scanned active compaction
    uint32_t allBodies = (uint32_t)world->bodies.count;
    uint32_t activeGroups = groupsOf256( awakeBodyCount );
    gpuPush( d, allBodies, 0, 0, 0 );
    gpuDispatch( d, KERNEL_clearTileMap, groupsOf( allBodies ) );
    gpuPush( d, awakeBodyCount, 0, 0, 0 );
    gpuDispatch( d, KERNEL_countActiveGroups, activeGroups );
    gpuBarrier( d );
    dispatchBlellochScan( d, activeGroups );
    gpuPush( d, awakeBodyCount, 0, activeGroups, 0 );
    gpuDispatch( d, KERNEL_scatterActive, activeGroups );
    gpuBarrier( d );

    // 3. 3-pass 8-bit 24-bit Morton radix sort (RADIX = 256, wave-size independent, leaves output in copy 1!)
    for ( uint32_t pass = 0; pass < 3u; ++pass )
    {
        gpuPush( d, awakeBodyCount, 8u * pass, activeGroups, pass & 1u );
        gpuDispatch( d, KERNEL_radixHistogram, activeGroups );
        gpuBarrier( d );
        dispatchBlellochScan( d, 256u * activeGroups );
        gpuPush( d, awakeBodyCount, 8u * pass, activeGroups, pass & 1u );
        gpuDispatch( d, KERNEL_radixScatter, activeGroups );
        gpuBarrier( d );
    }
    gpuPush( d, b3MaxInt( (int)awakeBodyCount, 1 ), 0, 0, 0 );
    gpuDispatch( d, KERNEL_gatherSortedAndReset, groupsOf( b3MaxInt( (int)awakeBodyCount, 1 ) ) );
    gpuBarrier( d );
    gpuPush( d, allBodies, 0, 0, 0 );
    gpuDispatch( d, KERNEL_copyInactiveStates, groupsOf( allBodies ) );
    gpuBarrier( d );
    gpuMark( d, "sort tiles" );
    gpuCut( d );

    // 4. Write indirect args (same-frame GPU-driven frozen rebuild whenever CTR_FROZEN_CHANGED > 0, dirty, or findAll!)
    uint32_t gCells = gridCells( gpu );
    uint32_t allShapes = (uint32_t)world->shapes.count;
    gpuBindStorage( d, 13, &gpu->args );
    gpuPush( d, groupsOf( allShapes ), groupsOf( 2u * gCells ), ( gpu->frozenDirty || gpu->findAll ) ? 1u : 0u, 0 );
    gpuDispatch( d, KERNEL_writeBroadArgs, 1u );
    gpuBarrierToArgs( d, &gpu->args );

    // Persistent Frozen Spatial Grid (rebuilt BEFORE active grid so grid[] scratch is never clobbered!)
    gpuPush( d, 2u * gCells, 0, 0, 0 );
    gpuDispatchIndirect( d, KERNEL_clearFrozenGrid, &gpu->args, 16 * ARGS_FROZEN_CELLS );
    gpuBarrier( d );
    gpuPush( d, allShapes, 0, 0, 0 );
    gpuDispatchIndirect( d, KERNEL_countFrozenShapes, &gpu->args, 16 * ARGS_FROZEN_SHAPES );
    gpuBarrier( d );
    gpuPush( d, gCells, 0, 0, 0 );
    gpuDispatchIndirect( d, KERNEL_copyFrozenCellCounts, &gpu->args, 16 * ARGS_FROZEN_CELLS );
    gpuBarrier( d );
    dispatchBlellochScan( d, gCells );
    gpuPush( d, gCells, 0, 0, 0 );
    gpuDispatchIndirect( d, KERNEL_storeFrozenOffsets, &gpu->args, 16 * ARGS_FROZEN_CELLS );
    gpuBarrier( d );
    gpuPush( d, allShapes, 0, 0, 0 );
    gpuBindStorage( d, 15, &gpu->frozenEntries );
    gpuDispatchIndirect( d, KERNEL_placeFrozenShapes, &gpu->args, 16 * ARGS_FROZEN_SHAPES );
    gpuBarrier( d );
    gpu->frozenDirty = false;

    // 5. Build active shape cell directory with contiguous 32B cellEntries[] (in constraints[])
    gpuPush( d, 2u * gCells, 0, 0, 0 );
    gpuDispatch( d, KERNEL_clearActiveGrid, groupsOf( 2u * gCells ) );
    gpuBarrier( d );
    gpuPush( d, 0, offLarge, 0, 0 );
    gpuDispatchIndirect( d, KERNEL_countActiveShapes, &gpu->args, 16 * ARGS_ACTIVE );
    gpuBarrier( d );
    dispatchBlellochScan( d, gCells );
    gpuPush( d, gCells, 0, 0, 0 );
    gpuDispatch( d, KERNEL_copyCellCounts, groupsOf( gCells ) );
    gpuBarrier( d );
    gpuBindStorage( d, 14, &gpu->contactData );
    gpuDispatchIndirect( d, KERNEL_placeActiveShapes, &gpu->args, 16 * ARGS_ACTIVE );
    gpuBarrier( d );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuPush( d, groupsOf( allShapes ), groupsOf( 2u * gCells ), 0u, 0 );
    gpuDispatch( d, KERNEL_writeBroadArgs, 1u );
    gpuBarrierToArgs( d, &gpu->args );

    // 6. Tiny high-occupancy broad-phase kernels -> homogeneous round / box / hull pair queues!
    // Dispatch broadStatic first so static ground/world contacts have priority over dynamic-dynamic pairs.
    if ( staticTree->proxyCount > 0 )
    {
        gpuBindInput( d, 1, &gpu->staticNodes, 0 );
        gpuDispatchIndirect( d, KERNEL_broadStatic, &gpu->args, 16 * ARGS_ACTIVE );
    }
    gpuDispatchIndirect( d, KERNEL_broadActive, &gpu->args, 16 * ARGS_ACTIVE );
    gpuBindStorage( d, 14, &gpu->frozenEntries );
    gpuDispatchIndirect( d, KERNEL_broadFrozen, &gpu->args, 16 * ARGS_FROZEN_BROAD );
    gpuPush( d, allShapes, offLarge, 0, 0 );
    gpuDispatchIndirect( d, KERNEL_broadLarge, &gpu->args, 16 * ARGS_LARGE );
    gpuBarrier( d );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuPush( d, groupsOf( allShapes ), groupsOf( 2u * gCells ), 0u, 0 );
    gpuDispatch( d, KERNEL_writeBroadArgs, 1u );
    gpuBarrierToArgs( d, &gpu->args );
    gpuMark( d, "broad" );
    gpuCut( d );

    // 7. Uniform narrow-phase kernels over homogeneous pair queues (ZERO divergence / register spill!)
    gpuDispatchIndirect( d, KERNEL_narrowRound, &gpu->args, 16 * ARGS_ROUND_QUEUE );
    gpuDispatchIndirect( d, KERNEL_narrowBox, &gpu->args, 16 * ARGS_BOX_QUEUE );
    gpuBindInput( d, 0, &gpu->hullData, 0 );
    gpuDispatchIndirect( d, KERNEL_collideHullQueue, &gpu->args, 16 * ARGS_HULL_QUEUE );
    gpuBarrier( d );
    gpuMark( d, "narrow" );

    if ( b3GpuLeavesPairs( world ) == false && !gpu->paced )
    {
        gpu->listOpen = true;
    }
    else
    {
        gpuBarrierToShared( d, &gpu->results[1 - gpu->current] );
        gpuSubmit( d );
        gpu->listOpen = false;
    }
    gpu->findAll = false;
    gpu->thawAll = false;
    gpu->thawBoxCount = 0u;
    gpu->stats.submit = b3GetMilliseconds( submitTicks );
    lap( gpu, "record collide" );
}

static void ( *s_waitCallback )( bool begin );
void b3SetGpuWaitCallback( void ( *callback )( bool begin ) ) { s_waitCallback = callback; }

static void waitForSolveTask( void* taskContext )
{
    b3GpuWorld* gpu = taskContext;
    if ( s_waitCallback != NULL ) s_waitCallback( true );
    uint64_t ticks = b3GetTicks();
    if ( ( gpu->paced ? gpuWaitPaced( gpu->device ) : gpuWait( gpu->device ) ) == false )
        gpu->lost = true;
    gpu->stats.wait = b3GetMilliseconds( ticks );
    if ( s_waitCallback != NULL ) s_waitCallback( false );
}
static void nothingTask( void* taskContext ) { (void)taskContext; }

static void packCpuContact( b3World* world, b3StepContext* context, int id, uint32_t color, uint32_t* manifoldAt,
                            GpuCpuContact* out, GpuManifold* manifoldsOut )
{
    b3Contact* contact = world->contacts.data + id;
    b3PrepareRecycledContact( contact, context->sims, context->staticSims );
    GpuCpuContact c = {
        .bodyA = (uint32_t)contact->edges[0].bodyId,
        .bodyB = (uint32_t)contact->edges[1].bodyId,
        .manifoldStart = *manifoldAt,
        .manifoldCount = (uint32_t)contact->manifoldCount,
        .friction = contact->friction,
        .restitution = contact->restitution,
        .rollingResistance = contact->rollingResistance,
        .color = color,
        .tangentVelocity = contact->tangentVelocity,
    };
    memcpy( out, &c, sizeof( c ) );
    for ( int i = 0; i < contact->manifoldCount; ++i )
        packManifold( manifoldsOut + *manifoldAt + i, contact->manifolds + i );
    *manifoldAt += (uint32_t)contact->manifoldCount;
    world->gpu->restitution = world->gpu->restitution || c.restitution > 0.0f;
}

bool b3GpuBeginSolve( b3World* world, b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    GpuDevice* d = gpu->device;
    uint64_t setupTicks = b3GetTicks();
    lap( gpu, "collide on the CPU" );
    b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    int awakeBodyCount = awakeSet->bodySims.count;
    int workerCount = world->workerCount;

    world->stepIndex += 1;
    gpu->lastCpuContacts = 0;
    context->awakeBodyCount = awakeBodyCount;
    b3AtomicStoreInt( &context->bulletBodyCount, 0 );
    context->bulletBodies = b3StackAlloc( &world->stack, awakeBodyCount * (int)sizeof( int ), "bullet bodies" );
    context->hitVelocities = b3StackAlloc( &world->stack, awakeBodyCount * (int)sizeof( b3BodyVelocity ), "hit velocities" );
    context->sims = awakeSet->bodySims.data;
    context->staticSims = b3GetSolverSet( world, b3_staticSet )->bodySims.data;
    context->states = awakeSet->bodyStates.data;
    context->graph = &world->constraintGraph;
    context->workerCount = workerCount;
    b3Array_Resize( world->bodyMoveEvents, awakeBodyCount );
    int jointIdCapacity = b3GetIdCapacity( &world->jointIdPool );
    int contactIdCapacity = b3GetIdCapacity( &world->contactIdPool );
    for ( int i = 0; i < workerCount; ++i )
    {
        b3TaskContext* tc = b3Array_Get( world->taskContexts, i );
        b3SetBitCountAndClear( &tc->jointStateBitSet, jointIdCapacity );
        b3SetBitCountAndClear( &tc->hitEventBitSet, contactIdCapacity );
        tc->hasHitEvents = false;
    }
    gpu->solvedCpuContacts = 0;
    if ( gpu->lost )
    {
        b3AddTask( context, b3_taskSolver, &waitForSolveTask, gpu );
        return true;
    }

    int cpuTotal = 0, cpuManifoldTotal = 0;
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        const b3GraphColor* color = world->constraintGraph.colors + i;
        cpuTotal += color->convexContacts.count + color->contacts.count;
        cpuManifoldTotal += color->convexContacts.count;
        for ( int j = 0; j < color->contacts.count; ++j )
            cpuManifoldTotal += color->contacts.data[j].manifoldCount;
    }
    gatherDirty( world, true );
    int lateBodies = gpu->dirtyCount;
    if ( gpu->cpuContactCapacity < cpuTotal )
    {
        int cap = growCapacity( gpu->cpuContactCapacity, cpuTotal );
        gpu->cpuContactIds = growArray( gpu->cpuContactIds, gpu->cpuContactCapacity, cap, sizeof( int ), 0 );
        gpu->cpuContactCapacity = cap;
    }
    uint64_t room = 256 * 5 + (uint64_t)cpuTotal * sizeof( GpuCpuContact ) + (uint64_t)cpuManifoldTotal * sizeof( GpuManifold ) +
                    (uint64_t)lateBodies * ( sizeof( GpuBodyPose ) + sizeof( GpuBodyProps ) ) + 256;
    uint64_t impulsesRoom = (uint64_t)b3MaxInt( cpuManifoldTotal, 1 ) * sizeof( GpuCpuImpulse );
    if ( gpu->listOpen && ( gpu->solveUpload.resource == NULL || gpu->solveUpload.size < room ||
                            gpu->impulsesOut.resource == NULL || gpu->impulsesOut.size < impulsesRoom ) )
    {
        gpuBarrierToShared( d, &gpu->results[1 - gpu->current] );
        gpuSubmit( d );
        gpu->listOpen = false;
    }
    if ( gpuReserve( d, &gpu->solveUpload, GPU_UPLOAD, room, false ) == false ||
         gpuReserve( d, &gpu->impulsesOut, GPU_READBACK, impulsesRoom, false ) == false )
    {
        if ( gpu->listOpen )
        {
            gpuBarrierToShared( d, &gpu->results[1 - gpu->current] );
            gpuSubmit( d );
            gpu->listOpen = false;
        }
        gpu->lost = true;
        b3AddTask( context, b3_taskSolver, &waitForSolveTask, gpu );
        return true;
    }

    Upload up = { gpu->solveUpload.mapped, 0 };
    uint64_t cpuContactsAt = uploadRoom( &up, (uint64_t)cpuTotal * sizeof( GpuCpuContact ) );
    uint64_t cpuManifoldsAt = uploadRoom( &up, (uint64_t)cpuManifoldTotal * sizeof( GpuManifold ) );
    uint64_t latePosesAt = uploadRoom( &up, (uint64_t)lateBodies * sizeof( GpuBodyPose ) );
    uint64_t latePropsAt = uploadRoom( &up, (uint64_t)lateBodies * sizeof( GpuBodyProps ) );
    GpuCpuContact* cpuContacts = (GpuCpuContact*)( up.base + cpuContactsAt );
    GpuManifold* cpuManifolds = (GpuManifold*)( up.base + cpuManifoldsAt );

    uint32_t cpuCount = 0, cpuManifoldCount = 0;
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        const b3GraphColor* color = world->constraintGraph.colors + i;
        for ( int j = 0; j < color->convexContacts.count + color->contacts.count; ++j )
        {
            int id = j < color->convexContacts.count ? color->convexContacts.data[j]
                                                     : color->contacts.data[j - color->convexContacts.count].contactId;
            packCpuContact( world, context, id, (uint32_t)i, &cpuManifoldCount, cpuContacts + cpuCount, cpuManifolds );
            gpu->cpuContactIds[cpuCount++] = id;
        }
    }
    gpu->solvedCpuContacts = (int)cpuCount;
    gpu->lastCpuContacts = (int)cpuCount;
    for ( int i = 0; i < lateBodies; ++i )
    {
        GpuBodyPose pose;
        GpuBodyProps props;
        bool propsChanged;
        packBody( world, gpu->dirtyBodies[i], &pose, &props, &propsChanged );
        memcpy( up.base + latePosesAt + (uint64_t)i * sizeof( pose ), &pose, sizeof( pose ) );
        memcpy( up.base + latePropsAt + (uint64_t)i * sizeof( props ), &props, sizeof( props ) );
    }

    GpuParams params = { .cpuContactCount = cpuCount, .cpuManifoldCount = cpuManifoldCount };
    writeParams( world, context, 1, params );

    uint32_t maxTiles = ( (uint32_t)awakeBodyCount + TILE_SIZE - 1u ) / TILE_SIZE;
    if ( gpu->listOpen && cpuCount == 0 && lateBodies == 0 )
    {
        // Single-submission fast path: collide and solve stay inside one GPU command list!
        GpuBuffer paramsSlot1 = gpu->params;
        paramsSlot1.address += 256;
        gpuBindParams( d, &paramsSlot1 );
        gpu->listOpen = false;
    }
    else
    {
        if ( gpu->listOpen )
        {
            gpuBarrierToShared( d, &gpu->results[1 - gpu->current] );
            gpuSubmit( d );
            gpu->listOpen = false;
        }
        gpuBegin( d );
        bindWorld( gpu, 1 );
    }
    if ( lateBodies > 0 )
    {
        dispatchUpload( d, KERNEL_uploadBodyProps, &gpu->solveUpload, latePropsAt, (uint32_t)lateBodies, sizeof( GpuBodyProps ), 0 );
        gpuBarrier( d );
        dispatchUpload( d, KERNEL_uploadBodyPoses, &gpu->solveUpload, latePosesAt, (uint32_t)lateBodies, sizeof( GpuBodyPose ), 0 );
        gpuBarrier( d );
    }
    if ( cpuCount > 0 )
    {
        gpuWrote( d, &gpu->solveUpload, cpuContactsAt, (uint64_t)cpuCount * sizeof( GpuCpuContact ) );
        gpuWrote( d, &gpu->solveUpload, cpuManifoldsAt, (uint64_t)cpuManifoldCount * sizeof( GpuManifold ) );
        gpuBindInput( d, 2, &gpu->solveUpload, cpuContactsAt );
        gpuBindInput( d, 3, &gpu->solveUpload, cpuManifoldsAt );
        gpuPush( d, cpuCount, 0, 0, 0 );
        gpuDispatch( d, KERNEL_prepareCpuContacts, groupsOf( cpuCount ) );
        gpuBarrier( d );
    }

    // 1. Tile prefix sum, scatter intra contacts (overflow > 192 spills to boundary!), canonical bitonic sort + 16-color prep
    gpuBindStorage( d, 13, &gpu->args );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeSolveArgs, 1u );
    gpuBarrierToArgs( d, &gpu->args );

    gpuDispatch( d, KERNEL_prepTileScan, groupsOf( b3MaxInt( (int)maxTiles, 1 ) ) );
    gpuBarrier( d );
    dispatchBlellochScan( d, b3MaxInt( (int)maxTiles, 1 ) );
    gpuDispatch( d, KERNEL_storeTileOffsets, groupsOf( b3MaxInt( (int)maxTiles, 1 ) ) );
    gpuBarrier( d );
    gpuDispatchIndirect( d, KERNEL_scatterIntraContacts, &gpu->args, 16 * ARGS_INTRA_RAW );
    gpuBarrier( d );

    gpuDispatchIndirect( d, KERNEL_prepTiles, &gpu->args, 16 * ARGS_TILES );
    gpuBarrier( d );
    // Refresh ARGS_BOUNDARY after spills from both scatterIntraContacts and prepTiles!
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeSolveArgs, 1u );
    gpuBarrierToArgs( d, &gpu->args );

    // Deterministic 12-color conflict-free boundary graph coloring (leaves grid[0..17*maxTiles) untouched!).
    uint32_t bndColorBase = ( 17u * maxTiles + 255u ) & ~255u;
    gpuPush( d, 0, 0, 0, bndColorBase );
    gpuDispatch( d, KERNEL_clearBoundaryClaims,
                 groupsOf( ( 1u + BND_COLOR_COUNT ) * (uint32_t)b3MaxInt( awakeBodyCount, 1 ) ) );
    gpuDispatchIndirect( d, KERNEL_initBoundaryColors, &gpu->args, 16 * ARGS_BOUNDARY );
    gpuBarrier( d );
    for ( uint32_t round = 0; round < BND_COLOR_ROUNDS; ++round )
    {
        gpuPush( d, 0, round, 0, bndColorBase );
        gpuDispatchIndirect( d, KERNEL_proposeBoundaryColors, &gpu->args, 16 * ARGS_BOUNDARY );
        gpuBarrier( d );
        gpuDispatchIndirect( d, KERNEL_claimBoundaryColors, &gpu->args, 16 * ARGS_BOUNDARY );
        gpuBarrier( d );
    }
    gpuDispatchIndirect( d, KERNEL_finishBoundaryColors, &gpu->args, 16 * ARGS_BOUNDARY );
    gpuBarrier( d );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeBoundaryColorArgs, 1u );
    gpuBarrierToArgs( d, &gpu->args );
    gpuDispatchIndirect( d, KERNEL_scatterBoundaryColors, &gpu->args, 16 * ARGS_BOUNDARY );
    gpuBarrier( d );
    gpuMark( d, "tile prep" );
    gpuCut( d );

    // 2. Per-substep coupled Tile-LDS TGS-Soft + 12-Color Boundary Gauss-Seidel (scale = 1.0) + Damped Overflow
    uint32_t subCount = (uint32_t)b3MaxInt( context->subStepCount, 1 );
    for ( uint32_t sub = 0; sub < subCount; ++sub )
    {
        gpuDispatchIndirect( d, KERNEL_applyBoundaryWarmStart, &gpu->args, 16 * ARGS_BOUNDARY );
        gpuBarrier( d );

        gpuPush( d, 0, sub, 1u, 0 );
        gpuDispatchIndirect( d, KERNEL_tileSubstep, &gpu->args, 16 * ARGS_TILES );
        gpuBarrier( d );

        for ( uint32_t col = 0; col < BND_COLOR_COUNT; ++col )
        {
            gpuPush( d, 0, 0, col, 0 );
            gpuDispatchIndirect( d, KERNEL_boundaryPushColor, &gpu->args, 16 * ( ARGS_BND_COLOR + col ) );
            gpuBarrier( d );
        }
        gpuDispatchIndirect( d, KERNEL_boundaryPushOverflow, &gpu->args, 16 * ( ARGS_BND_COLOR + BND_COLOR_COUNT ) );
        gpuBarrier( d );

        gpuPush( d, 0, sub, 2u, 0 );
        gpuDispatchIndirect( d, KERNEL_tileSubstep, &gpu->args, 16 * ARGS_TILES );
        gpuBarrier( d );

        for ( uint32_t col = 0; col < BND_COLOR_COUNT; ++col )
        {
            gpuPush( d, 0, 0, col, 0 );
            gpuDispatchIndirect( d, KERNEL_boundaryRelaxColor, &gpu->args, 16 * ( ARGS_BND_COLOR + col ) );
            gpuBarrier( d );
        }
        gpuDispatchIndirect( d, KERNEL_boundaryRelaxOverflow, &gpu->args, 16 * ( ARGS_BND_COLOR + BND_COLOR_COUNT ) );
        gpuBarrier( d );
        gpuPush( d, 0, 0, 0u, 0 );
        gpuDispatchIndirect( d, KERNEL_applyBoundaryDelta, &gpu->args, 16 * ARGS_ACTIVE );
        gpuBarrier( d );
    }
    gpuMark( d, "solve" );

    if ( gpu->restitution )
    {
        for ( int r = 0; r < world->restitutionIterations; ++r )
        {
            gpuDispatchIndirect( d, KERNEL_restituteBouncy, &gpu->args, 16 * ARGS_BOUNCY );
            gpuBarrier( d );
            gpuPush( d, 0, 0, 0u, 0 );
            gpuDispatchIndirect( d, KERNEL_applyBoundaryDelta, &gpu->args, 16 * ARGS_ACTIVE );
            gpuBarrier( d );
        }
    }
    gpuMark( d, "restitution" );
    gpuCut( d );

    // 3. Store surviving impulses into warmCurr ping-pong table + wake sleeping + hits
    gpuBindStorage( d, 13, &gpu->wakesOut );
    gpuBindStorage( d, 15, &gpu->hitsOut );
    gpuDispatchIndirect( d, KERNEL_storeWarmAndEvents, &gpu->args, 16 * ARGS_CONSTRAINTS );
    if ( cpuManifoldCount > 0 )
    {
        gpuBindStorage( d, 14, &gpu->impulsesOut );
        gpuPush( d, cpuManifoldCount, 0, 0, 0 );
        gpuDispatch( d, KERNEL_storeCpuImpulses, groupsOf( cpuManifoldCount ) );
    }
    gpuBarrier( d );
    gpuMark( d, "store" );

    // 4. Active-only finish bodies + shapes
    gpuBindStorage( d, 13, &gpu->args );
    gpuBindStorage( d, 14, &gpu->results[1 - gpu->current] );
    gpuBindStorage( d, 15, &gpu->fastOut );
    gpuDispatchIndirect( d, KERNEL_startWays, &gpu->args, 16 * ARGS_ACTIVE );
    gpuDispatchIndirect( d, KERNEL_finishBodies, &gpu->args, 16 * ARGS_ACTIVE );
    gpuBarrier( d );
    gpuDispatchIndirect( d, KERNEL_finishShapes, &gpu->args, 16 * ARGS_ACTIVE );
    gpuBarrier( d );
    gpuMark( d, "finish" );

    // 5. Continuous sweep for fast bodies
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeSweepArgs, 1u );
    gpuBarrierToArgs( d, &gpu->args );
    gpuBindInput( d, 0, &gpu->hullData, 0 );
    gpuBindInput( d, 1, &gpu->staticNodes, 0 );
    if ( world->broadPhase.trees[b3_staticBody].proxyCount > 0 )
    {
        gpuDispatchIndirect( d, KERNEL_sweepShapes, &gpu->args, 16 * ARGS_FAST_SHAPES );
        gpuBarrier( d );
    }
    gpuBindStorage( d, 14, &gpu->results[1 - gpu->current] );
    gpuDispatchIndirect( d, KERNEL_stopBodies, &gpu->args, 16 * ARGS_FAST_BODIES );
    gpuBarrier( d );
    gpuDispatchIndirect( d, KERNEL_finishFastShapes, &gpu->args, 16 * ARGS_FAST_SHAPES );
    gpuBarrier( d );
    gpuMark( d, "sweep" );

    if ( mayRest( world, gpu->step + 1 ) )
    {
        gpuBindStorage( d, 13, &gpu->awakeBodies );
        gpuPush( d, (uint32_t)awakeBodyCount, 0, 0, 0 );
        gpuDispatch( d, KERNEL_startIslands, groupsOf( (uint32_t)awakeBodyCount ) );
        gpuBarrier( d );
        gpuBindStorage( d, 13, &gpu->args );
        gpuDispatchIndirect( d, KERNEL_joinIslands, &gpu->args, 16 * ARGS_CONSTRAINTS );
        gpuBarrier( d );
        gpuBindStorage( d, 13, &gpu->awakeBodies );
        gpuDispatch( d, KERNEL_markRestless, groupsOf( (uint32_t)awakeBodyCount ) );
        gpuBarrier( d );
        gpuDispatch( d, KERNEL_countRestful, groupsOf( (uint32_t)awakeBodyCount ) );
        gpuBarrier( d );
    }

    gpuBindStorage( d, 14, &gpu->countersOut );
    gpuPush( d, COUNTER_COUNT, 0, 0, 0 );
    gpuDispatch( d, KERNEL_storeCounters, groupsOf( COUNTER_COUNT ) );
    gpuMark( d, "islands" );

    gpuFetch( d, &gpu->countersOut, COUNTER_COUNT * 4 );
    gpuFetch( d, &gpu->fastOut, (uint64_t)b3MinInt( awakeBodyCount, FAST_FETCHED ) * sizeof( GpuFastBody ) );
    gpuFetch( d, &gpu->hitsOut, MOST_HITS * sizeof( GpuHit ) );
    gpuFetch( d, &gpu->wakesOut, MOST_WAKES * 4 );
    if ( cpuManifoldCount > 0 )
        gpuFetch( d, &gpu->impulsesOut, (uint64_t)cpuManifoldCount * sizeof( GpuCpuImpulse ) );
    gpuBarrierToShared( d, &gpu->results[1 - gpu->current] );
    gpuSubmit( d );

    world->profile.solverSetup = b3GetMilliseconds( setupTicks );
    lap( gpu, "record solve" );
    context->constraintTicks = b3GetTicks();
    if ( gpu->paced )
    {
        waitForSolveTask( gpu );
        b3AddTask( context, b3_taskSolver, &nothingTask, gpu );
    }
    else
    {
        b3AddTask( context, b3_taskSolver, &waitForSolveTask, gpu );
    }
    return true;
}

static b3BodyVelocity velocityBefore( b3World* world, int bodyId )
{
    const b3GpuWorld* gpu = world->gpu;
    const b3GpuPose* before = ensureResultsStaged( world, 1 - gpu->current );
    if ( before == NULL || bodyId >= gpu->resultsStageCap[1 - gpu->current] )
        return ( b3BodyVelocity ){ 0 };
    return before[bodyId].step == gpu->resultStep - 1 ? ( b3BodyVelocity ){ before[bodyId].v, before[bodyId].w } : ( b3BodyVelocity ){ 0 };
}

static void readCpuImpulses( b3World* world, b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    b3TaskContext* taskContext = world->taskContexts.data;
    float threshold = -world->hitEventThreshold;
    const GpuCpuImpulse* impulse = gpu->impulsesOut.mapped;
    for ( int i = 0; i < gpu->solvedCpuContacts; ++i )
    {
        b3Contact* contact = world->contacts.data + gpu->cpuContactIds[i];
        bool hit = false;
        for ( int j = 0; j < contact->manifoldCount; ++j, ++impulse )
        {
            b3Manifold* m = contact->manifolds + j;
            m->frictionImpulse = impulse->friction;
            m->twistImpulse = impulse->twist;
            m->rollingImpulse = impulse->rolling;
            for ( int k = 0; k < m->pointCount; ++k )
            {
                b3ManifoldPoint* p = m->points + k;
                p->normalImpulse = impulse->normal[k];
                p->totalNormalImpulse = impulse->totalNormal[k];
                p->normalVelocity = impulse->normalVelocity[k];
                hit = hit || ( p->normalVelocity < threshold && p->totalNormalImpulse > 0.0f );
            }
        }
        if ( hit && ( contact->flags & b3_simEnableHitEvent ) != 0 )
        {
            for ( int side = 0; side < 2; ++side )
            {
                const b3Body* body = world->bodies.data + contact->edges[side].bodyId;
                if ( body->setIndex == b3_awakeSet )
                    context->hitVelocities[body->localIndex] = velocityBefore( world, contact->edges[side].bodyId );
            }
            b3SetBit( &taskContext->hitEventBitSet, (uint32_t)contact->contactId );
            taskContext->hasHitEvents = true;
        }
    }
}

static void printPassTimes( b3GpuWorld* gpu, const uint32_t* c )
{
    static struct { const char* name; float ms; } sums[32];
    static int count, steps;
    const b3GpuStats* s = &gpu->stats;
    for ( int i = 0; i < s->markCount; ++i )
    {
        int k = 0;
        while ( k < count && strcmp( sums[k].name, s->markNames[i] ) != 0 ) k += 1;
        if ( k == count ) sums[count++].name = s->markNames[i];
        sums[k].ms += s->markMs[i];
    }
    if ( ++steps < 30 ) return;
    float total = 0.0f;
    for ( int k = 0; k < count; ++k ) total += sums[k].ms;
    printf( "gpu step: %.3f ms, active %u, tiles %u, frozen %u, large %u, cell %.3f, contacts %u (intra %u, bnd %u, bndOv %u, rQ %u, bQ %u, hullQ %u, warm %u):",
            total / steps, c[CTR_ACTIVE], c[CTR_TILES], c[CTR_FROZEN], c[CTR_LARGE], gpu->cellSize, c[CTR_CONSTRAINTS], c[CTR_INTRA_RAW],
            c[CTR_BOUNDARY], c[CTR_BND_COLOR_SIZE + BND_COLOR_COUNT], c[CTR_ROUND_QUEUE], c[CTR_BOX_QUEUE], c[CTR_HULL_QUEUE], c[CTR_WARM_USED] );
    for ( int k = 0; k < count; ++k )
    {
        printf( " %s %.3f", sums[k].name, sums[k].ms / steps );
        sums[k].ms = 0.0f;
    }
    printf( "\n" );
    fflush( stdout );
    steps = 0;
}

void b3GpuFinishSolve( b3World* world, b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    lap( gpu, "wait" );
    gpu->hitCount = 0;
    gpu->fastCount = 0;
    b3AtomicStoreInt( &gpu->bulletCount, 0 );
    if ( gpu->lost ) { giveUp( world ); return; }

    gpu->current = 1 - gpu->current;
    gpu->warmCurr = 1 - gpu->warmCurr;
    gpu->resultStep = gpu->step;
    gpu->resultsSlotStep[gpu->current] = gpu->step;
    b3AtomicStoreInt( &gpu->resultsStageStep[gpu->current], 0 );
    b3AtomicStoreInt( &gpu->boxesStageStep, 0 );
    // O(1) stale invalidation via monotonic epoch (replaces O(N) loop over all bodies!)
    int nextEpoch = world->gpuTouched.gpuEpoch + 1;
    if ( nextEpoch <= 0 )
    {
        memset( world->gpuTouched.stale, 0, (size_t)gpu->bodyCapacity * sizeof( b3AtomicInt ) );
        nextEpoch = 1;
    }
    world->gpuTouched.gpuEpoch = nextEpoch;
    b3AtomicStoreInt( &world->gpuTouched.treesStale, 1 );

    const uint32_t* c = gpu->countersOut.mapped;
    if ( c[CTR_WARM_WRITTEN] > (uint32_t)gpu->constraintCapacity )
    {
        gpu->warmCleared[1 - gpu->warmCurr] = false;
        gpu->warmWritten[1 - gpu->warmCurr] = 0;
    }
    else
    {
        gpu->warmWritten[1 - gpu->warmCurr] = c[CTR_WARM_WRITTEN];
    }
    gpu->lastContacts = (int)c[CTR_CONSTRAINTS];
    {
        uint32_t maxQ = c[CTR_CONSTRAINTS];
        if ( c[CTR_BOX_QUEUE] > maxQ ) maxQ = c[CTR_BOX_QUEUE];
        if ( c[CTR_ROUND_QUEUE] > maxQ ) maxQ = c[CTR_ROUND_QUEUE];
        if ( c[CTR_HULL_QUEUE] > maxQ ) maxQ = c[CTR_HULL_QUEUE];
        if ( c[CTR_INTRA_RAW] > maxQ ) maxQ = c[CTR_INTRA_RAW];
        if ( c[CTR_BOUNDARY] > maxQ ) maxQ = c[CTR_BOUNDARY];
        gpu->lastMaxQueue = (int)maxQ;
    }
    gpu->hitCount = b3MinInt( (int)c[CTR_HITS], (int)MOST_HITS );
    gpu->fastCount = (int)c[CTR_FAST];
    if ( gpu->fastCount > FAST_FETCHED && gpuFetchNow( gpu->device, &gpu->fastOut, (uint64_t)gpu->fastCount * sizeof( GpuFastBody ) ) == false )
    {
        gpu->fastCount = FAST_FETCHED;
        gpu->lost = true;
    }
    // Pre-stage on single thread before readCpuImpulses and parallel Box3D finalize tasks.
    if ( gpu->fastCount > 0 || gpu->hitCount > 0 || gpu->solvedCpuContacts > 0 )
        ensureResultsStaged( world, 1 - gpu->current );
    if ( gpu->fastCount > 0 )
    {
        ensureResultsStaged( world, gpu->current );
        ensureBoxesStaged( world );
    }
    readCpuImpulses( world, context );
    gpu->restingCount = (int)c[CTR_RESTING];
    gpu->movingCount = (int)c[CTR_MOVING];
    gpu->restfulCount = (int)c[CTR_RESTFUL];
    gpu->frozenCount = (int)c[CTR_FROZEN];
    gpu->wakeCount = b3MinInt( (int)c[CTR_WAKES], (int)MOST_WAKES );
    if ( c[CTR_SIZES] > 0 || c[CTR_ACTIVE] > 0 )
    {
        float nextCell = findCellSize( c + CTR_SIZES );
        if ( ( c[CTR_LARGE] > MOST_LARGE_SHAPES && nextCell > gpu->cellSize ) ||
             nextCell > gpu->cellSize * 1.15f || nextCell < gpu->cellSize * 0.7f )
        {
            gpu->cellSize = nextCell;
            gpu->frozenDirty = true;
        }
    }
    if ( c[CTR_DROPPED] > 0 )
    {
        gpu->constraintCapacity = b3MaxInt( 2 * gpu->constraintCapacity, gpu->constraintCapacity + 2 * (int)c[CTR_DROPPED] );
        gpu->findAll = true;
    }

    b3GpuStats* s = &gpu->stats;
    s->gpuContacts = (int)c[CTR_CONSTRAINTS];
    s->cpuContacts = gpu->solvedCpuContacts;
    s->solved = (int)c[CTR_CONSTRAINTS];
    s->recycled = (int)c[CTR_WARM_USED];
    s->finished = gpu->fastCount;
    s->fast = (int)c[CTR_FAST_BODIES];
    s->swept = (int)c[CTR_SWEPT];
    s->frozen = (int)c[CTR_FROZEN];
    s->added = (int)c[CTR_BOUNDARY];
    s->colors = 16;
    s->overflow = (int)c[CTR_BOUNDARY];
    float idle = gpuTakeIdle( gpu->device );
    s->idle = gpu->paced ? idle : 0.0f;
    s->markCount = gpuGetMarks( gpu->device, s->markNames, s->markMs, 32 );
    if ( gpu->printTimes ) printPassTimes( gpu, c );
    lap( gpu, "take results" );
}

int b3GpuGetFinalizeCount( const b3World* world ) { return world->gpu->fastCount; }

int b3GpuPrepareFinalize( b3StepContext* context, int i )
{
    b3World* world = context->world;
    b3GpuWorld* gpu = world->gpu;
    const GpuFastBody* fast = (const GpuFastBody*)gpu->fastOut.mapped + i;
    int id = (int)fast->id;
    b3Body* body = world->bodies.data + id;
    int prevSlot = 1 - gpu->current;
    if ( gpu->resultsStage[prevSlot] != NULL && id < gpu->resultsStageCap[prevSlot] &&
         gpu->resultsStage[prevSlot][id].step == gpu->resultStep - 1 )
        applyResult( world, body, gpu->resultsStage[prevSlot] + id );
    b3BodyState* state = context->states + body->localIndex;
    uint32_t flags = state->flags | ( fast->state.flags & b3_isSpeedCapped );
    *state = fast->state;
    state->flags = flags;
    return body->localIndex;
}

void b3GpuTakeFinalized( b3World* world, int simIndex )
{
    b3GpuWorld* gpu = world->gpu;
    const b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    const b3BodySim* sim = awakeSet->bodySims.data + simIndex;
    const b3BodyState* state = awakeSet->bodyStates.data + simIndex;
    const b3Body* body = world->bodies.data + sim->bodyId;
    if ( gpu->resultsStage[gpu->current] != NULL && sim->bodyId < gpu->resultsStageCap[gpu->current] )
    {
        b3GpuPose* result = gpu->resultsStage[gpu->current] + sim->bodyId;
        *result = ( b3GpuPose ){
            sim->transform.q, sim->transform.p, gpu->resultStep, state->linearVelocity, body->sleepTime, state->angularVelocity,
            sim->flags | POSE_IS_NEWS };
    }
    world->gpuTouched.bodies[sim->bodyId] = 1;
    for ( int shapeId = body->headShapeId; shapeId != B3_NULL_INDEX; shapeId = world->shapes.data[shapeId].nextShapeId )
        world->gpuTouched.shapes[shapeId] |= b3_gpuTouchBounds;
    gpu->props[sim->bodyId].id = UINT32_MAX;
    b3AtomicStoreInt( world->gpuTouched.stale + sim->bodyId, world->gpuTouched.gpuEpoch );
    if ( ( sim->flags & ( b3_isBullet | b3_isFast ) ) == ( b3_isBullet | b3_isFast ) )
        b3AtomicFetchAddInt( &gpu->bulletCount, 1 );
}

bool b3GpuKeepsBounds( b3World* world, int shapeId )
{
    if ( b3GpuIsStepping( world ) == false ) return false;
    world->gpu->treeDue[shapeId] = 1;
    return true;
}

void b3GpuEndFinalize( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( b3AtomicLoadInt( &gpu->bulletCount ) > 0 )
    {
        b3AtomicStoreInt( &gpu->bulletCount, 0 );
        const GpuFastBody* fast = gpu->fastOut.mapped;
        for ( int i = 0; i < gpu->fastCount; ++i )
        {
            const b3Body* body = world->bodies.data + fast[i].id;
            if ( ( body->flags & b3_isBullet ) != 0 )
                b3GpuTakeFinalized( world, body->localIndex );
        }
    }
    gpu->fastCount = 0;
    b3Array_Clear( world->bodyMoveEvents );
    world->gpuTouched.eventsDue = gpu->lost == false;
    lap( gpu, "end finalize" );
}

static b3ShapeId makeShapeId( const b3World* world, uint32_t id )
{
    return ( b3ShapeId ){ (int)id + 1, world->worldId, world->shapes.data[id].generation };
}

static b3ContactHitEvent makeHit( b3World* world, const GpuHit* hit )
{
    b3BodyVelocity a = velocityBefore( world, (int)hit->bodyA ), b = velocityBefore( world, (int)hit->bodyB );
    return ( b3ContactHitEvent ){
        .shapeIdA = makeShapeId( world, hit->shapeA ),
        .shapeIdB = makeShapeId( world, hit->shapeB ),
        .point = hit->point,
        .normal = hit->normal,
        .approachSpeed = hit->speed,
        .userMaterialIdA = b3GetShapeMaterials( world->shapes.data + hit->shapeA )->userMaterialId,
        .userMaterialIdB = b3GetShapeMaterials( world->shapes.data + hit->shapeB )->userMaterialId,
        .linearVelocityA = a.linearVelocity,
        .angularVelocityA = a.angularVelocity,
        .linearVelocityB = b.linearVelocity,
        .angularVelocityB = b.angularVelocity,
    };
}

void b3GpuAddHits( b3World* world, b3StepContext* context )
{
    B3_UNUSED( context );
    b3GpuWorld* gpu = world->gpu;
    if ( gpu == NULL || gpu->stepping == false || gpu->hitsApart ) return;
    const GpuHit* hits = gpu->hitsOut.mapped;
    for ( int i = 0; i < gpu->hitCount; ++i )
        b3Array_Push( world->contactHitEvents, makeHit( world, hits + i ) );
}

void b3World_KeepGpuHits( b3WorldId worldId, bool apart )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world != NULL && world->gpu != NULL ) world->gpu->hitsApart = apart;
}
int b3World_GetGpuHitCount( b3WorldId worldId )
{
    const b3World* world = b3GetUnlockedWorldFromId( worldId );
    return world != NULL && world->gpu != NULL && world->gpu->hitsApart ? world->gpu->hitCount : 0;
}
bool b3World_GetGpuHit( b3WorldId worldId, int index, b3ContactHitEvent* event )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    const GpuHit* hit = (const GpuHit*)world->gpu->hitsOut.mapped + index;
    const b3Shape* shapes = world->shapes.data;
    if ( shapes[hit->shapeA].id != (int)hit->shapeA || shapes[hit->shapeB].id != (int)hit->shapeB ) return false;
    *event = makeHit( world, hit );
    return true;
}

void b3World_SetGpuPace( b3WorldId worldId, float ms )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world != NULL && world->gpu != NULL )
    {
        world->gpu->paceMs = ms;
        world->gpu->paceTicks = b3GetTicks();
        gpuHurry( world->gpu->device, false );
    }
}
void b3World_HurryGpu( b3WorldId worldId )
{
    b3World* world = b3GetWorldFromId( worldId );
    if ( world != NULL && world->gpu != NULL ) gpuHurry( world->gpu->device, true );
}
void b3World_SetGpuMotionSpeed( b3WorldId worldId, float minSpeed )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world != NULL && world->gpu != NULL )
    {
        world->gpu->slowestMotion = minSpeed;
        world->gpu->motionSpeed = b3MaxFloat( world->gpu->motionSpeed, minSpeed );
    }
}
int b3World_GetGpuMotions( b3WorldId worldId, b3GpuMotion* motions, int capacity )
{
    B3_UNUSED( worldId ); B3_UNUSED( motions ); B3_UNUSED( capacity );
    return 0;
}

bool b3World_HasGpuPoses( b3WorldId worldId )
{
    const b3World* world = b3GetUnlockedWorldFromId( worldId );
    return world != NULL && world->gpu != NULL && world->gpu->active && world->gpu->stats.active;
}

bool b3World_GetBodyMotion( b3WorldId worldId, b3BodyId bodyId, b3GpuBodyMotion* out )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world == NULL || out == NULL )
        return false;
    int id = bodyId.index1 - 1;
    if ( id < 0 || id >= world->bodies.count )
        return false;
    const b3Body* body = world->bodies.data + id;
    if ( body->id != id || body->generation != bodyId.generation )
        return false;
    const b3SolverSet* set = b3GetSolverSet( world, body->setIndex );
    const b3BodySim* sim = set->bodySims.data + body->localIndex;
    bool awake = body->setIndex == b3_awakeSet;
    out->mass = body->mass;
    out->gravityScale = sim->gravityScale;
    out->awake = awake;
    if ( awake && world->gpu != NULL && world->gpuTouched.stale != NULL &&
         b3AtomicLoadInt( world->gpuTouched.stale + id ) != world->gpuTouched.gpuEpoch )
    {
        const b3GpuPose* r = latestResult( world, id );
        if ( r != NULL )
        {
            out->transform = ( b3WorldTransform ){ r->p, r->q };
            out->center = b3TransformWorldPoint( out->transform, sim->localCenter );
            out->linearVelocity = r->v;
            out->angularVelocity = r->w;
            return true;
        }
    }
    out->transform = sim->transform;
    out->center = sim->center;
    if ( awake )
    {
        const b3BodyState* state = set->bodyStates.data + body->localIndex;
        out->linearVelocity = state->linearVelocity;
        out->angularVelocity = state->angularVelocity;
    }
    else
    {
        out->linearVelocity = b3Vec3_zero;
        out->angularVelocity = b3Vec3_zero;
    }
    return true;
}

b3GpuPoses b3World_GetGpuPoses( b3WorldId worldId )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    b3GpuPoses poses = { 0 };
    if ( world != NULL && world->gpu != NULL && world->gpu->active && world->gpu->stats.active )
    {
        const b3GpuWorld* gpu = world->gpu;
        poses.last = ensureResultsStaged( world, gpu->current );
        poses.before = ensureResultsStaged( world, 1 - gpu->current );
        poses.step = gpu->resultStep;
        poses.count = b3MinInt( world->bodies.count, (int)( gpu->results[0].size / sizeof( b3GpuPose ) ) );
    }
    return poses;
}
void* b3World_ShareGpuPoses( b3WorldId worldId )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world == NULL || world->gpu == NULL || world->gpu->active == false || world->gpu->stats.active == false )
        return NULL;
    return gpuShare( world->gpu->device, &world->gpu->results[world->gpu->current] );
}

bool b3World_EnableGpu( b3WorldId worldId, int minContacts, char* error, int errorCapacity )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world == NULL ) return false;
    if ( world->gpu == NULL )
    {
        GpuDevice* device = gpuCreateDevice( error, errorCapacity );
        return device != NULL && b3World_EnableGpuWith( worldId, minContacts, device );
    }
    world->gpu->minContacts = b3MaxInt( minContacts, 1 );
    return true;
}
GpuDevice* b3CreateGpuDevice( char* error, int errorCapacity ) { return gpuCreateDevice( error, errorCapacity ); }
void b3DestroyGpuDevice( GpuDevice* device ) { if ( device != NULL ) gpuDestroyDevice( device ); }

bool b3World_EnableGpuWith( b3WorldId worldId, int minContacts, GpuDevice* device )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world == NULL || world->gpu != NULL )
    {
        b3DestroyGpuDevice( device );
    }
    else
    {
        world->gpu = b3AllocZero( sizeof( b3GpuWorld ) );
        world->gpu->device = device;
        world->gpu->stats.enabled = true;
        world->gpu->printTimes = getenv( "BOX3D_GPU_TIMES" ) != NULL;
        const char* freeze = getenv( "BOX3D_GPU_FREEZE" );
        world->gpu->neverFreeze = freeze != NULL && atoi( freeze ) == 0;
        snprintf( world->gpu->stats.device, sizeof( world->gpu->stats.device ), "%s", gpuDeviceName( device ) );
        b3GpuForget( world );
    }
    if ( world != NULL ) world->gpu->minContacts = b3MaxInt( minContacts, 1 );
    return world != NULL;
}

void b3GpuDestroy( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu == NULL ) return;
    gpuWait( gpu->device );
    GpuBuffer* buffers[] = {
        &gpu->bodies, &gpu->states, &gpu->masses, &gpu->bodyProps, &gpu->awakeBodies,
        &gpu->shapes, &gpu->shapeMats, &gpu->aabbs, &gpu->hullData, &gpu->staticNodes,
        &gpu->contactData,
        &gpu->warm[0], &gpu->warm[1], &gpu->warmSlots[0], &gpu->warmSlots[1], &gpu->grid, &gpu->frozenGrid, &gpu->frozenEntries,
        &gpu->solverStates, &gpu->intraContacts, &gpu->boundaryDelta, &gpu->tileMap,
        &gpu->lists, &gpu->counters, &gpu->args,
        &gpu->params, &gpu->poseUpload, &gpu->propsUpload, &gpu->collideUpload, &gpu->solveUpload,
        &gpu->countersOut, &gpu->results[0], &gpu->results[1], &gpu->fastOut,
        &gpu->impulsesOut, &gpu->hitsOut, &gpu->motionsOut, &gpu->wakesOut,
    };
    for ( int i = 0; i < (int)( sizeof( buffers ) / sizeof( buffers[0] ) ); ++i )
        gpuFreeBuffer( gpu->device, buffers[i] );
    gpuDestroyDevice( gpu->device );

#define FREE_ARRAY( data, count, size ) if ( ( data ) != NULL ) b3Free( data, (size_t)( count ) * ( size ) )
    FREE_ARRAY( world->gpuTouched.bodies, gpu->bodyCapacity, 1 );
    FREE_ARRAY( world->gpuTouched.shapes, gpu->shapeCapacity, 1 );
    FREE_ARRAY( gpu->props, gpu->bodyCapacity, sizeof( GpuBodyProps ) );
    FREE_ARRAY( gpu->shapeKinds, gpu->shapeCapacity, 1 );
    FREE_ARRAY( gpu->shapeStatic, gpu->shapeCapacity, 1 );
    FREE_ARRAY( gpu->treeDue, gpu->shapeCapacity, 1 );
    FREE_ARRAY( world->gpuTouched.stale, gpu->bodyCapacity, sizeof( b3AtomicInt ) );
    FREE_ARRAY( gpu->listed, gpu->bodyCapacity, 1 );
    FREE_ARRAY( gpu->dirtyBodies, gpu->bodyCapacity, sizeof( int ) );
    FREE_ARRAY( gpu->hulls, gpu->hullTableSize, sizeof( HullEntry ) );
    FREE_ARRAY( gpu->hullWords, gpu->hullWordCapacity, 4 );
    FREE_ARRAY( gpu->cpuContactIds, gpu->cpuContactCapacity, sizeof( int ) );
    FREE_ARRAY( gpu->resultsStage[0], gpu->resultsStageCap[0], sizeof( b3GpuPose ) );
    FREE_ARRAY( gpu->resultsStage[1], gpu->resultsStageCap[1], sizeof( b3GpuPose ) );
    FREE_ARRAY( gpu->boxesStage, gpu->boxesStageCap, sizeof( GpuAabb ) );
    FREE_ARRAY( gpu->hashScratch, gpu->hashScratchCap, sizeof( uint64_t ) );
#undef FREE_ARRAY
    b3Free( gpu, sizeof( b3GpuWorld ) );
    world->gpu = NULL;
    world->gpuTouched = ( b3GpuTouched ){ 0 };
}

void b3World_DisableGpu( b3WorldId worldId )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world != NULL && world->gpu != NULL )
    {
        b3GpuLeave( world );
        b3GpuDestroy( world );
    }
}

b3GpuStats b3World_GetGpuStats( b3WorldId worldId )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    return world != NULL && world->gpu != NULL ? world->gpu->stats : ( b3GpuStats ){ 0 };
}

uint64_t b3GpuRunDetMathTest( GpuDevice* device )
{
    if ( device == NULL ) return 0;
    GpuBuffer out = { 0 }, params = { 0 };
    if ( gpuReserve( device, &out, GPU_READBACK, 64, false ) == false ||
         gpuReserve( device, &params, GPU_UPLOAD, 256, false ) == false )
    {
        gpuFreeBuffer( device, &out );
        gpuFreeBuffer( device, &params );
        return 0;
    }
    if ( params.mapped != NULL ) memset( params.mapped, 0, 256 );
    gpuBegin( device );
    gpuBindParams( device, &params );
    gpuBindStorage( device, 12, &out );
    gpuDispatch( device, KERNEL_detMathSelfTest, 1 );
    gpuFetch( device, &out, 64 );
    gpuSubmit( device );
    uint64_t hash = 0;
    if ( gpuWait( device ) && out.mapped != NULL )
    {
        const uint32_t* words = (const uint32_t*)out.mapped;
        hash = (uint64_t)words[0] | ( (uint64_t)words[1] << 32 );
    }
    gpuFreeBuffer( device, &out );
    gpuFreeBuffer( device, &params );
    return hash;
}

uint64_t b3World_GetGpuStateHash( b3WorldId worldId )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world == NULL || world->gpu == NULL || world->gpu->active == false )
        return 0;
    b3GpuWorld* gpu = world->gpu;
    GpuDevice* d = gpu->device;
    if ( gpu->listOpen )
    {
        gpuBarrierToShared( d, &gpu->results[1 - gpu->current] );
        gpuSubmit( d );
        gpu->listOpen = false;
    }
    if ( gpuWait( d ) == false )
    {
        gpu->lost = true;
        return 0;
    }
    uint32_t count = (uint32_t)world->bodies.count;
    uint32_t groups = ( count + 63u ) / 64u;
    if ( groups == 0u )
        return 0xcbf29ce484222325ULL;
    if ( gpu->hashScratchCap < (int)groups )
    {
        int newCap = growCapacity( gpu->hashScratchCap, (int)groups );
        gpu->hashScratch = growArray( gpu->hashScratch, gpu->hashScratchCap, newCap, sizeof( uint64_t ), 0 );
        gpu->hashScratchCap = newCap;
    }
    gpuBegin( d );
    bindWorld( gpu, 0 );
    gpuPush( d, count, 0u, 0u, 0u );
    gpuDispatch( d, KERNEL_hashWorldState, groups );
    gpuSubmit( d );
    if ( gpuWait( d ) == false ||
         gpuReadbackBuffer( d, &gpu->tileMap, (uint64_t)gpu->bodyCapacity * 4u, gpu->hashScratch, (uint64_t)groups * sizeof( uint64_t ) ) == false )
    {
        gpu->lost = true;
        return 0;
    }
    uint64_t h = 0xcbf29ce484222325ULL;
    for ( uint32_t g = 0; g < groups; ++g )
    {
        h ^= gpu->hashScratch[g];
        h *= 0x100000001b3ULL;
    }
    return h;
}

struct b3GpuSnapshot
{
    bool active;
    GpuBuffer bodies, states, masses, bodyProps, awakeBodies;
    GpuBuffer shapes, shapeMats, aabbs, bodyStill, hullData;
    GpuBuffer warmPrev, warmSlotsPrev, frozenGrid, frozenEntries, results[2];

    uint32_t step, resultStep, enteredStep, treeStep, cpuUntil, nextRest, restSteps;
    uint32_t resultsSlotStep[2];
    int current, warmCurr;
    uint32_t warmTableSize;
    uint32_t warmWritten[2];
    bool warmCleared[2];
    int lastContacts;
    int lastMaxQueue;
    uint32_t frozenGridCells;
    bool frozenDirty;
    int bodyCount, shapeCount, bodyCapacity, shapeCapacity;
    int constraintCapacity;
    uint32_t lastAwakeCount;
    float cellSize;
    bool restitution, findAll, thawAll, awakeChanged, woke, shapesWoke, cpuFindsAll;
    int restingCount, movingCount, restfulCount, frozenCount, lastCpuContacts, wakeCount, hitCount;
    int kindCounts[KIND_COUNT];
    int treesStale;
    bool eventsDue;
    b3GpuStats stats;

    GpuBodyProps* props;
    uint8_t* listed;
    uint8_t* staleClean;
    uint8_t* shapeKinds;
    uint8_t* shapeStatic;
    uint8_t* treeDue;
    uint8_t* touchedBodies;
    uint8_t* touchedShapes;
    HullEntry* hulls;
    int hullTableSize, hullCount;
    uint32_t* hullWords;
    uint32_t hullWordCount, hullWordCapacity, hullWordsUploaded;
    uint32_t wakesOut[MOST_WAKES];
};

bool b3GpuSnapshotIsActive( const b3GpuSnapshot* snap )
{
    return snap != NULL && snap->active;
}

static bool snapCopyVec( GpuDevice* d, GpuBuffer* dst, const GpuBuffer* src, uint64_t bytes, bool restore )
{
    if ( bytes == 0 )
        return true;
    if ( !restore && gpuReserve( d, dst, GPU_LOCAL, bytes, false ) == false )
        return false;
    return restore ? gpuCopyBuffer( d, (GpuBuffer*)src, 0, dst, 0, bytes )
                   : gpuCopyBuffer( d, dst, 0, src, 0, bytes );
}

bool b3GpuCaptureSnapshot( b3World* world, b3GpuSnapshot** slot )
{
    if ( world == NULL || world->gpu == NULL || slot == NULL )
        return false;
    b3GpuWorld* gpu = world->gpu;
    if ( *slot == NULL )
        *slot = b3AllocZero( sizeof( b3GpuSnapshot ) );
    b3GpuSnapshot* s = *slot;
    s->active = gpu->active;
    s->step = gpu->step;
    s->cpuUntil = gpu->cpuUntil;
    s->nextRest = gpu->nextRest;
    s->restSteps = gpu->restSteps;
    if ( gpu->active == false )
        return false;

    GpuDevice* d = gpu->device;
    if ( gpu->listOpen )
    {
        gpuBarrierToShared( d, &gpu->results[1 - gpu->current] );
        gpuSubmit( d );
        gpu->listOpen = false;
    }
    if ( gpuWait( d ) == false )
    {
        gpu->lost = true;
        return false;
    }

    uint64_t bodies = (uint64_t)gpu->bodyCapacity;
    uint64_t shapes = (uint64_t)gpu->shapeCapacity;
    uint64_t warmBytes = (uint64_t)gpu->warmTableSize * SIZE_WARM_ENTRY;
    uint64_t warmSlotBytes = (uint64_t)gpu->warmWritten[1 - gpu->warmCurr] * 4u;
    uint64_t hullBytes = (uint64_t)gpu->hullWordCount * 4u;
    uint32_t gCells = gridCells( gpu );
    uint64_t frozenGridBytes = ( (uint64_t)2 * gCells + shapes + 256u ) * 4u;

    bool ok = true;
    ok = ok && snapCopyVec( d, &s->bodies, &gpu->bodies, bodies * SIZE_BODY, false );
    ok = ok && snapCopyVec( d, &s->states, &gpu->states, bodies * SIZE_STATE, false );
    ok = ok && snapCopyVec( d, &s->masses, &gpu->masses, bodies * SIZE_MASS, false );
    ok = ok && snapCopyVec( d, &s->bodyProps, &gpu->bodyProps, bodies * sizeof( GpuBodyProps ), false );
    ok = ok && snapCopyVec( d, &s->awakeBodies, &gpu->awakeBodies, bodies * 4u, false );
    ok = ok && snapCopyVec( d, &s->shapes, &gpu->shapes, shapes * sizeof( GpuShapeGeom ), false );
    ok = ok && snapCopyVec( d, &s->shapeMats, &gpu->shapeMats, shapes * sizeof( GpuShapeMat ), false );
    ok = ok && snapCopyVec( d, &s->aabbs, &gpu->aabbs, shapes * sizeof( GpuAabb ), false );
    ok = ok && snapCopyVec( d, &s->bodyStill, &gpu->tileMap, bodies * 4u, false );
    ok = ok && snapCopyVec( d, &s->hullData, &gpu->hullData, hullBytes, false );
    ok = ok && snapCopyVec( d, &s->warmPrev, &gpu->warm[1 - gpu->warmCurr], warmBytes, false );
    ok = ok && snapCopyVec( d, &s->warmSlotsPrev, &gpu->warmSlots[1 - gpu->warmCurr], warmSlotBytes, false );
    ok = ok && snapCopyVec( d, &s->frozenGrid, &gpu->frozenGrid, frozenGridBytes, false );
    ok = ok && snapCopyVec( d, &s->frozenEntries, &gpu->frozenEntries, shapes * sizeof( GpuAabb ), false );
    ok = ok && snapCopyVec( d, &s->results[0], &gpu->results[0], bodies * sizeof( b3GpuPose ), false );
    ok = ok && snapCopyVec( d, &s->results[1], &gpu->results[1], bodies * sizeof( b3GpuPose ), false );
    if ( !ok )
    {
        s->active = false;
        return false;
    }

    if ( s->bodyCapacity < gpu->bodyCapacity )
    {
        s->props = growArray( s->props, s->bodyCapacity, gpu->bodyCapacity, sizeof( GpuBodyProps ), 0 );
        s->listed = growArray( s->listed, s->bodyCapacity, gpu->bodyCapacity, 1, 0 );
        s->staleClean = growArray( s->staleClean, s->bodyCapacity, gpu->bodyCapacity, 1, 0 );
        s->touchedBodies = growArray( s->touchedBodies, s->bodyCapacity, gpu->bodyCapacity, 1, 0 );
        s->bodyCapacity = gpu->bodyCapacity;
    }
    if ( s->shapeCapacity < gpu->shapeCapacity )
    {
        s->shapeKinds = growArray( s->shapeKinds, s->shapeCapacity, gpu->shapeCapacity, 1, 0 );
        s->shapeStatic = growArray( s->shapeStatic, s->shapeCapacity, gpu->shapeCapacity, 1, 0 );
        s->treeDue = growArray( s->treeDue, s->shapeCapacity, gpu->shapeCapacity, 1, 0 );
        s->touchedShapes = growArray( s->touchedShapes, s->shapeCapacity, gpu->shapeCapacity, 1, 0 );
        s->shapeCapacity = gpu->shapeCapacity;
    }
    if ( s->hullTableSize < gpu->hullTableSize )
    {
        s->hulls = growArray( s->hulls, s->hullTableSize, gpu->hullTableSize, sizeof( HullEntry ), 0 );
        s->hullTableSize = gpu->hullTableSize;
    }
    if ( s->hullWordCapacity < gpu->hullWordCount )
    {
        int newCap = growCapacity( (int)s->hullWordCapacity, (int)gpu->hullWordCount );
        s->hullWords = growArray( s->hullWords, (int)s->hullWordCapacity, newCap, 4u, 0 );
        s->hullWordCapacity = (uint32_t)newCap;
    }
    memcpy( s->props, gpu->props, (size_t)gpu->bodyCapacity * sizeof( GpuBodyProps ) );
    memcpy( s->listed, gpu->listed, (size_t)gpu->bodyCapacity );
    int epoch = world->gpuTouched.gpuEpoch;
    for ( int i = 0; i < gpu->bodyCapacity; ++i )
        s->staleClean[i] = world->gpuTouched.stale[i].value == epoch ? 1 : 0;
    memcpy( s->touchedBodies, world->gpuTouched.bodies, (size_t)gpu->bodyCapacity );
    memcpy( s->shapeKinds, gpu->shapeKinds, (size_t)gpu->shapeCapacity );
    memcpy( s->shapeStatic, gpu->shapeStatic, (size_t)gpu->shapeCapacity );
    memcpy( s->treeDue, gpu->treeDue, (size_t)gpu->shapeCapacity );
    memcpy( s->touchedShapes, world->gpuTouched.shapes, (size_t)gpu->shapeCapacity );
    memcpy( s->kindCounts, gpu->kindCounts, sizeof( s->kindCounts ) );
    if ( gpu->hullTableSize > 0 )
        memcpy( s->hulls, gpu->hulls, (size_t)gpu->hullTableSize * sizeof( HullEntry ) );
    if ( gpu->hullWordCount > 0 )
        memcpy( s->hullWords, gpu->hullWords, (size_t)gpu->hullWordCount * 4u );
    s->hullCount = gpu->hullCount;
    s->hullWordCount = gpu->hullWordCount;
    s->hullWordsUploaded = gpu->hullWordsUploaded;
    if ( gpu->wakeCount > 0 && gpu->wakesOut.mapped != NULL )
        memcpy( s->wakesOut, gpu->wakesOut.mapped, (size_t)gpu->wakeCount * 4u );

    s->resultStep = gpu->resultStep;
    s->enteredStep = gpu->enteredStep;
    s->resultsSlotStep[0] = gpu->resultsSlotStep[0];
    s->resultsSlotStep[1] = gpu->resultsSlotStep[1];
    s->treeStep = gpu->treeStep;
    s->current = gpu->current;
    s->warmCurr = gpu->warmCurr;
    s->warmTableSize = gpu->warmTableSize;
    s->warmWritten[0] = gpu->warmWritten[0];
    s->warmWritten[1] = gpu->warmWritten[1];
    s->warmCleared[0] = gpu->warmCleared[0];
    s->warmCleared[1] = gpu->warmCleared[1];
    s->lastContacts = gpu->lastContacts;
    s->lastMaxQueue = gpu->lastMaxQueue;
    s->frozenGridCells = gCells;
    s->frozenDirty = gpu->frozenDirty;
    s->bodyCount = world->bodies.count;
    s->shapeCount = world->shapes.count;
    s->constraintCapacity = gpu->constraintCapacity;
    s->lastAwakeCount = gpu->lastAwakeCount;
    s->cellSize = gpu->cellSize;
    s->restitution = gpu->restitution;
    s->findAll = gpu->findAll;
    s->thawAll = gpu->thawAll;
    s->awakeChanged = gpu->awakeChanged;
    s->woke = gpu->woke;
    s->shapesWoke = gpu->shapesWoke;
    s->cpuFindsAll = gpu->cpuFindsAll;
    s->restingCount = gpu->restingCount;
    s->movingCount = gpu->movingCount;
    s->restfulCount = gpu->restfulCount;
    s->frozenCount = gpu->frozenCount;
    s->lastCpuContacts = gpu->lastCpuContacts;
    s->wakeCount = gpu->wakeCount;
    s->hitCount = gpu->hitCount;
    s->treesStale = b3AtomicLoadInt( &world->gpuTouched.treesStale );
    s->eventsDue = world->gpuTouched.eventsDue;
    s->stats = gpu->stats;
    return true;
}

bool b3GpuRestoreSnapshot( b3World* world, const b3GpuSnapshot* s )
{
    if ( world == NULL || world->gpu == NULL || s == NULL )
        return false;
    b3GpuWorld* gpu = world->gpu;
    if ( s->active == false )
    {
        b3GpuForget( world );
        gpu->step = s->step;
        gpu->cpuUntil = s->cpuUntil;
        gpu->nextRest = s->nextRest;
        gpu->restSteps = s->restSteps;
        return true;
    }
    GpuDevice* d = gpu->device;
    if ( gpu->listOpen )
    {
        gpuBarrierToShared( d, &gpu->results[1 - gpu->current] );
        gpuSubmit( d );
        gpu->listOpen = false;
    }
    if ( gpuWait( d ) == false )
    {
        gpu->lost = true;
        return false;
    }
    reserveBodies( world, b3MaxInt( s->bodyCapacity, world->bodies.count ) );
    reserveShapes( world, b3MaxInt( s->shapeCapacity, world->shapes.count ) );
    gpu->constraintCapacity = s->constraintCapacity;
    gpu->lastContacts = s->lastContacts;
    gpu->lastMaxQueue = s->lastMaxQueue;
    gpu->warmTableSize = s->warmTableSize;
    if ( reserveAll( world ) == false ||
         gpuReserve( d, &gpu->hullData, GPU_LOCAL, (uint64_t)b3MaxInt( (int)s->hullWordCount, 16 ) * 4u, true ) == false )
    {
        gpu->lost = true;
        return false;
    }
    gpu->warmTableSize = s->warmTableSize;

    uint64_t bodies = (uint64_t)s->bodyCapacity;
    uint64_t shapes = (uint64_t)s->shapeCapacity;
    uint64_t warmBytes = (uint64_t)s->warmTableSize * SIZE_WARM_ENTRY;
    uint64_t warmSlotBytes = (uint64_t)s->warmWritten[1 - s->warmCurr] * 4u;
    uint64_t hullBytes = (uint64_t)s->hullWordCount * 4u;
    bool frozenGridMatch = gridCells( gpu ) == s->frozenGridCells;
    uint64_t frozenGridBytes = frozenGridMatch ? ( (uint64_t)2 * s->frozenGridCells + shapes + 256u ) * 4u : 0u;

    bool ok = true;
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->bodies, &gpu->bodies, bodies * SIZE_BODY, true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->states, &gpu->states, bodies * SIZE_STATE, true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->masses, &gpu->masses, bodies * SIZE_MASS, true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->bodyProps, &gpu->bodyProps, bodies * sizeof( GpuBodyProps ), true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->awakeBodies, &gpu->awakeBodies, bodies * 4u, true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->shapes, &gpu->shapes, shapes * sizeof( GpuShapeGeom ), true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->shapeMats, &gpu->shapeMats, shapes * sizeof( GpuShapeMat ), true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->aabbs, &gpu->aabbs, shapes * sizeof( GpuAabb ), true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->bodyStill, &gpu->tileMap, bodies * 4u, true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->hullData, &gpu->hullData, hullBytes, true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->warmPrev, &gpu->warm[1 - s->warmCurr], warmBytes, true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->warmSlotsPrev, &gpu->warmSlots[1 - s->warmCurr], warmSlotBytes, true );
    if ( frozenGridMatch )
    {
        ok = ok && snapCopyVec( d, (GpuBuffer*)&s->frozenGrid, &gpu->frozenGrid, frozenGridBytes, true );
        ok = ok && snapCopyVec( d, (GpuBuffer*)&s->frozenEntries, &gpu->frozenEntries, shapes * sizeof( GpuAabb ), true );
    }
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->results[0], &gpu->results[0], bodies * sizeof( b3GpuPose ), true );
    ok = ok && snapCopyVec( d, (GpuBuffer*)&s->results[1], &gpu->results[1], bodies * sizeof( b3GpuPose ), true );
    if ( !ok )
        return false;

    memcpy( gpu->props, s->props, (size_t)s->bodyCapacity * sizeof( GpuBodyProps ) );
    memcpy( gpu->listed, s->listed, (size_t)s->bodyCapacity );
    memcpy( world->gpuTouched.bodies, s->touchedBodies, (size_t)s->bodyCapacity );
    memcpy( gpu->shapeKinds, s->shapeKinds, (size_t)s->shapeCapacity );
    memcpy( gpu->shapeStatic, s->shapeStatic, (size_t)s->shapeCapacity );
    memcpy( gpu->treeDue, s->treeDue, (size_t)s->shapeCapacity );
    memcpy( world->gpuTouched.shapes, s->touchedShapes, (size_t)s->shapeCapacity );
    memcpy( gpu->kindCounts, s->kindCounts, sizeof( gpu->kindCounts ) );
    if ( gpu->hullTableSize < s->hullTableSize )
    {
        gpu->hulls = growArray( gpu->hulls, gpu->hullTableSize, s->hullTableSize, sizeof( HullEntry ), 0 );
        gpu->hullTableSize = s->hullTableSize;
    }
    if ( s->hullTableSize > 0 )
        memcpy( gpu->hulls, s->hulls, (size_t)s->hullTableSize * sizeof( HullEntry ) );
    if ( gpu->hullWordCapacity < s->hullWordCount )
    {
        int newCap = growCapacity( (int)gpu->hullWordCapacity, (int)s->hullWordCount );
        gpu->hullWords = growArray( gpu->hullWords, (int)gpu->hullWordCapacity, newCap, 4u, 0 );
        gpu->hullWordCapacity = (uint32_t)newCap;
    }
    if ( s->hullWordCount > 0 )
        memcpy( gpu->hullWords, s->hullWords, (size_t)s->hullWordCount * 4u );
    gpu->hullCount = s->hullCount;
    gpu->hullWordCount = s->hullWordCount;
    gpu->hullWordsUploaded = s->hullWordsUploaded;
    if ( s->wakeCount > 0 && gpu->wakesOut.mapped != NULL )
        memcpy( gpu->wakesOut.mapped, s->wakesOut, (size_t)s->wakeCount * 4u );

    gpu->step = s->step;
    gpu->resultStep = s->resultStep;
    gpu->enteredStep = s->enteredStep;
    gpu->resultsSlotStep[0] = s->resultsSlotStep[0];
    gpu->resultsSlotStep[1] = s->resultsSlotStep[1];
    gpu->treeStep = s->treeStep;
    gpu->cpuUntil = s->cpuUntil;
    gpu->nextRest = s->nextRest;
    gpu->restSteps = s->restSteps;
    gpu->current = s->current;
    gpu->warmCurr = s->warmCurr;
    gpu->warmWritten[0] = s->warmWritten[0];
    gpu->warmWritten[1] = s->warmWritten[1];
    gpu->warmCleared[0] = s->warmCleared[0];
    gpu->warmCleared[1] = s->warmCleared[1];
    gpu->warmCleared[gpu->warmCurr] = false;
    gpu->lastContacts = s->lastContacts;
    gpu->lastAwakeCount = s->lastAwakeCount;
    gpu->cellSize = s->cellSize;
    gpu->restitution = s->restitution;
    gpu->findAll = s->findAll;
    gpu->thawAll = s->thawAll;
    gpu->awakeChanged = s->awakeChanged;
    gpu->woke = s->woke;
    gpu->shapesWoke = s->shapesWoke;
    gpu->cpuFindsAll = s->cpuFindsAll;
    gpu->restingCount = s->restingCount;
    gpu->movingCount = s->movingCount;
    gpu->restfulCount = s->restfulCount;
    gpu->frozenCount = s->frozenCount;
    gpu->lastCpuContacts = s->lastCpuContacts;
    gpu->wakeCount = s->wakeCount;
    gpu->hitCount = s->hitCount;
    gpu->stats = s->stats;
    gpu->active = true;
    gpu->stats.active = true;
    gpu->frozenDirty = frozenGridMatch ? s->frozenDirty : true;
    gpu->staticNodesUploaded = false;
    b3AtomicStoreInt( &gpu->resultsStageStep[0], 0 );
    b3AtomicStoreInt( &gpu->resultsStageStep[1], 0 );
    b3AtomicStoreInt( &gpu->boxesStageStep, 0 );

    int nextEpoch = world->gpuTouched.gpuEpoch + 1;
    if ( nextEpoch <= 0 )
    {
        memset( world->gpuTouched.stale, 0, (size_t)gpu->bodyCapacity * sizeof( b3AtomicInt ) );
        nextEpoch = 1;
    }
    world->gpuTouched.gpuEpoch = nextEpoch;
    for ( int i = 0; i < s->bodyCapacity; ++i )
        world->gpuTouched.stale[i].value = s->staleClean[i] ? nextEpoch : 0;
    for ( int i = s->bodyCapacity; i < gpu->bodyCapacity; ++i )
        world->gpuTouched.stale[i].value = nextEpoch;
    b3AtomicStoreInt( &world->gpuTouched.treesStale, s->treesStale );
    world->gpuTouched.eventsDue = s->eventsDue;
    return true;
}

void b3GpuDestroySnapshot( b3World* world, b3GpuSnapshot* s )
{
    if ( s == NULL )
        return;
    if ( world != NULL && world->gpu != NULL && world->gpu->device != NULL )
    {
        GpuDevice* d = world->gpu->device;
        GpuBuffer* buffers[] = {
            &s->bodies, &s->states, &s->masses, &s->bodyProps, &s->awakeBodies,
            &s->shapes, &s->shapeMats, &s->aabbs, &s->bodyStill, &s->hullData,
            &s->warmPrev, &s->warmSlotsPrev, &s->frozenGrid, &s->frozenEntries, &s->results[0], &s->results[1],
        };
        for ( int i = 0; i < (int)( sizeof( buffers ) / sizeof( buffers[0] ) ); ++i )
            gpuFreeBuffer( d, buffers[i] );
    }
    if ( s->props ) b3Free( s->props, (size_t)s->bodyCapacity * sizeof( GpuBodyProps ) );
    if ( s->listed ) b3Free( s->listed, (size_t)s->bodyCapacity );
    if ( s->staleClean ) b3Free( s->staleClean, (size_t)s->bodyCapacity );
    if ( s->touchedBodies ) b3Free( s->touchedBodies, (size_t)s->bodyCapacity );
    if ( s->shapeKinds ) b3Free( s->shapeKinds, (size_t)s->shapeCapacity );
    if ( s->shapeStatic ) b3Free( s->shapeStatic, (size_t)s->shapeCapacity );
    if ( s->treeDue ) b3Free( s->treeDue, (size_t)s->shapeCapacity );
    if ( s->touchedShapes ) b3Free( s->touchedShapes, (size_t)s->shapeCapacity );
    if ( s->hulls ) b3Free( s->hulls, (size_t)s->hullTableSize * sizeof( HullEntry ) );
    if ( s->hullWords ) b3Free( s->hullWords, (size_t)s->hullWordCapacity * 4u );
    b3Free( s, sizeof( b3GpuSnapshot ) );
}
