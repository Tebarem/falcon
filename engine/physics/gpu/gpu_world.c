// The CPU's side of the GPU step: keeps the GPU's copy of the world up to date, records the passes and
// brings the results back. The structs here are those of shaders/physics_types.slang.
//
// While a world is on the GPU, contacts between convex shapes exist only there; Box3D's own are those with
// meshes, height fields and compounds. A step is two command lists and one wait. The first goes off as soon as
// what the CPU changed is packed: it goes up, contacts are found and collided. The CPU collides its meshes
// meanwhile. The second has their manifolds: all touching contacts are colored and solved, and the bodies get
// their new poses.
//
// Contacts are solved color by color over the whole world (contact_solver.slang), or, when there are many of them,
// mostly by region: bodies near each other by one group of threads, in its own memory (solve_regions.slang).
//
// The bodies stay there from step to step too. Each step leaves a copy of where they are where the CPU can read
// it (results, by body id), and their Box3D structs are out of date (gpuTouched.stale) until something asks for
// one: b3GpuSyncBody then fills it in. The same goes for the boxes and the trees of what moves. Only what the
// CPU changed goes up again. Bodies that moved far in a step are swept there as well (sweep_bodies.slang). The CPU
// only finishes the steps of bodies with a shape that is its own, of bullets, and of fast ones on their way past a
// mesh, a height field or a sensor.
//
// Getting on the GPU (enter) hands the CPU's contacts over with their manifolds, and getting off (b3GpuLeave)
// makes them again from what the GPU has: neither loses the warm start.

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

// (Box3D's own, in physics_world.c)
float b3DefaultFrictionCallback( float frictionA, uint64_t materialA, float frictionB, uint64_t materialB );
float b3DefaultRestitutionCallback( float restitutionA, uint64_t materialA, float restitutionB, uint64_t materialB );
void b3RemoveNonTouchingContact( b3World* world, int setIndex, int localIndex );

#define GPU_BODY_STATIC ( 1u << 31 )
#define GPU_BODY_ASLEEP ( 1u << 30 )
#define GPU_BODY_ASLEEP_DYNAMIC ( 1u << 29 )
#define GPU_BODY_AWAKE ( 1u << 28 )
#define GPU_BODY_ON_CPU ( 1u << 27 )
#define POSE_IS_NEWS B3_GPU_POSE_IS_NEWS
#define STATE_TOUCHING 2u
#define STATE_COLOR_SHIFT 8
#define OVERFLOW_COLOR 31
#define COLOR_COUNT 32
// By regions is faster when there is much to solve in many colors, contacts times colors: 100,000 objects in a tub
// (280,000 x 18), a city coming down (200,000 x 31). For 40,000 in the tub (105,000 x 18) it is slower.
#define REGIONS_FROM 3500000
#define REGIONS_UNTIL 2500000
#define MOST_HITS 4096
#define MOST_MOTIONS 1024
#define MOST_WAKES 1024
#define FAST_FETCHED 1024  // (of the bodies the CPU finishes: more are rare, and fetched when known)
#define POOL_SLOTS 8
#define LEAST_STEPS_BETWEEN_RESTS 120
#define MOST_STEPS_BETWEEN_RESTS 3600
#define STEPS_ON_CPU 300
#define SHAPE_WOKE 0x80  // (in gpuTouched.shapes, with b3_gpuTouchBounds)
#define CONTACTS_PER_BODY 5  // to make room for before there are any
#define HULL_BYTES 960       // (a box's)
#define REGION_SIZE 128
#define NO_REGION 0xFFFFFFFFu
#define STEPS_BETWEEN_SORTS 4

enum { SHAPE_CAN_RECYCLE = 1, SHAPE_HIT_EVENTS = 2, SHAPE_LARGE_FACES = 4, SHAPE_NO_PAIRS = 8, SHAPE_BOUNDED = 16 };
enum { RULE_SLEEP = 1, RULE_CONTINUOUS = 2, RULE_FREEZE = 4 };
enum { LIST_ROUND, LIST_HULL_ROUND, LIST_HULLS, LIST_LARGE_HULLS, NARROW_PHASE_COUNT, LIST_MOVED = 4, LIST_LARGE, LIST_UNCOLORED, LIST_PROPOSED, LIST_TOUCHING, LIST_COUNT };
enum
{
    COUNTER_HITS = 8, COUNTER_RESTITUTION, COUNTER_MOTIONS, COUNTER_WAKES, COUNTER_DROPPED, COUNTER_KEPT, COUNTER_SOLVED,
    COUNTER_POOL_HIGH, COUNTER_POOL_FREE, COUNTER_ADDED, COUNTER_GRID, COUNTER_RESTING, COUNTER_MOVING, COUNTER_FAST, COUNTER_RESTFUL,
    COUNTER_BETWEEN, COUNTER_TOUCHING, COUNTER_FAST_BODIES, COUNTER_FAST_SHAPES, COUNTER_SWEPT, COUNTER_FROZEN, COUNTER_COLOR_SIZE = 32, COUNTER_SIZES = 128, COUNTER_BETWEEN_SIZE = 384, COUNTER_COUNT = 448,
};
enum { ARGS_FAST_BODIES = 0, ARGS_FAST_SHAPES, ARGS_POOL = 8, ARGS_SOLVED, ARGS_TOUCHING, ARGS_COLORS, ARGS_COUNT = ARGS_COLORS + COLOR_COUNT };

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
    float pad2;
    float still[8];  // (the GPU's own)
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
typedef struct GpuShape
{
    b3Vec3 c1;
    float radius;
    b3Vec3 c2;
    uint32_t type;
    uint32_t hull, id, body, flags;
    float friction, restitution, rollingResistance, rollingRadius;
    b3Vec3 tangentVelocity;
    int32_t group;
    uint64_t category, mask;
    uint32_t born, changed;
    float margin;
    float fastMotion;
} GpuShape;
typedef struct GpuAabb
{
    b3Vec3 lower;
    uint32_t id;
    b3Vec3 upper;
    uint32_t moved;
} GpuAabb;
typedef struct GpuContact
{
    uint32_t shapeA, shapeB, bodyA, bodyB;
    float friction, restitution, rollingResistance;
    uint32_t flags;
    b3Vec3 tangentVelocityA;
    uint32_t manifold;
    b3Vec3 tangentVelocityB;
    uint32_t state;
} GpuContact;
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
typedef struct GpuKeptContact
{
    uint32_t shapeA, shapeB, state, pad;
    GpuManifold manifold;
} GpuKeptContact;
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
    uint32_t gridMask, pairMask, contactCapacity, bodyStride;
    uint32_t colorLimit;
    float motionSpeed, dt;
    uint32_t rules;
    uint32_t regionCount, regionColorLimit, solveRegions, pad;
} GpuParams;

_Static_assert( sizeof( GpuBodyProps ) == 160, "GpuBodyProps" );
_Static_assert( sizeof( GpuBodyPose ) == 64, "GpuBodyPose" );
_Static_assert( sizeof( GpuShape ) == 112, "GpuShape" );
_Static_assert( sizeof( GpuContact ) == 64, "GpuContact" );
_Static_assert( sizeof( GpuManifold ) == 208, "GpuManifold" );
_Static_assert( sizeof( GpuCpuImpulse ) == 80, "GpuCpuImpulse" );
_Static_assert( sizeof( GpuKeptContact ) == 224, "GpuKeptContact" );
_Static_assert( sizeof( GpuParams ) == 160, "GpuParams" );
_Static_assert( sizeof( GpuFastBody ) == 80, "GpuFastBody" );
_Static_assert( sizeof( b3GpuPose ) == 64, "b3GpuPose is the shaders' BodyResult" );
_Static_assert( sizeof( b3TreeNode ) == 32, "b3TreeNode is the shaders' TreeNode" );

// (sizes of what only the shaders see)
#define SIZE_BODY 64
#define SIZE_STATE 64
#define SIZE_MASS 32
#define SIZE_UNPUSHED 32
#define SIZE_CONTACT_STATE 80
#define SIZE_CONSTRAINT 64
#define SIZE_FRICTION_CONSTRAINT 32
#define SIZE_IMPULSES 64

typedef struct HullEntry
{
    const b3HullData* hull;
    uint64_t hash;
    uint32_t offset;  // (in float4s)
    bool largeFaces;
} HullEntry;

// Whose a shape's contacts are.
typedef enum ShapeKind
{
    KIND_NONE,    // no contacts: a sensor, or there is no such shape
    KIND_CONVEX,  // the GPU's, with others like it
    KIND_FIXED,   // the CPU's: a mesh, a height field or a compound that is static or kinematic
    KIND_CPU,     // the same on a dynamic body, or one that wants touch events: the world steps on the CPU
    KIND_COUNT,
} ShapeKind;

// The CPU's constraints of one color.
typedef struct ColorRange
{
    uint32_t start, count;
} ColorRange;

struct b3GpuWorld
{
    GpuDevice* device;
    int minContacts;
    bool active;    // the contacts of convex shapes are on the GPU, and only there
    bool stepping;  // this step is on the GPU
    bool lost;
    bool restitution;  // (some shape has it)

    uint32_t step;      // (of all there were, on the GPU or not)
    uint32_t cpuUntil;  // the CPU has the world at least until this one
    bool prepared;      // its buffers were made for what there was then
    uint32_t nextRest;  // from here on it may get it for its bodies to sleep
    uint32_t restSteps;  // (from one try to the next)

    int bodyCapacity, shapeCapacity;
    GpuBodyProps* props;    // by body id: what the GPU has
    uint8_t* listed;        // by body id: it is in awakeBodies
    int* dirtyBodies;       // (ids of those to pack)
    int dirtyCount;
    uint8_t* treeDue;       // by shape id: the CPU made its box fatter, and its tree doesn't have it
    uint8_t* shapeKinds;    // by shape id
    uint8_t* shapeStatic;   // by shape id: its box is in the static tree
    int kindCounts[KIND_COUNT];
    float cellSize;

    HullEntry* hulls;  // (a hash table)
    int hullTableSize, hullCount;
    uint32_t* hullWords;  // (all of them)
    uint32_t hullWordCount, hullWordCapacity, hullWordsUploaded;

    // The world on the GPU:
    GpuBuffer bodies, states, masses, bodyProps, awakeBodies;
    GpuBuffer shapes, aabbs, hullData, staticNodes;
    GpuBuffer contacts, contactStates, manifolds, pool;
    GpuBuffer constraints, frictionConstraints, impulses, solverStates;
    GpuBuffer grid, gridBoxes, pairTable, bodyColors, claims, colorContacts, unpushed;
    GpuBuffer lists, counters, args;
    // To it:
    GpuBuffer params, poseUpload, propsUpload, seedUpload, seedManifoldUpload, collideUpload, solveUpload;
    // From it:
    GpuBuffer countersOut, fastOut, impulsesOut, hitsOut, motionsOut, wakesOut, keptOut;
    // The bodies after the last step and after the one before (b3GpuPose by body id: whose step number is
    // another is not good), and the shapes' boxes (GpuAabb by shape id: always what the GPU has).
    GpuBuffer results[2], boxesOut;
    int current;             // (which of the results is the last)
    uint32_t resultStep;     // (and of which step)
    uint32_t treeStep;       // the trees have the boxes that changed until here
    b3AtomicInt treeLock;
    bool cpuFindsAll;        // the CPU has to look for all contacts

    bool awakeChanged;       // awakeBodies isn't who is awake
    b3AtomicInt poseCount, propsCount;
    int fastCount;           // bodies whose step the CPU finishes
    b3AtomicInt bulletCount;
    int restingCount, movingCount, restfulCount;

    // Contacts on their way to the GPU, in seedUpload.
    int seedCount, seedManifoldCount;
    bool woke;       // bodies woke up: their contacts have to go to the GPU
    bool resetPool;  // the GPU starts without contacts
    bool findAll;    // all shapes look for contacts
    bool shapesWoke;  // some are SHAPE_WOKE

    // The pool of contacts: room, slots in use and free ones among them, as of the last step.
    int contactCapacity, poolHigh, poolFree;
    int colorLimit, regionColorLimit, colorRounds;
    int colorSizes[COLOR_COUNT];  // (the last step's)
    int betweenSizes[COLOR_COUNT];  // (and those solved by color)

    // Moving bodies near each other are solved together (solve_regions.slang): who with whom, as of some step.
    bool useRegions, printTimes, neverFreeze;
    int lastCpuContacts;
    int forceRegions;  // 1: always, -1: never

    // (printTimes: what the CPU does in a step, from one lap to the next)
    struct
    {
        const char* name;
        float ms;
    } laps[24];
    int lapCount;
    bool hitsApart;  // (b3World_KeepGpuHits)
    uint64_t lapTicks;
    int regionCount;
    uint32_t nextSort;
    void* sortedInto;  // (the buffer that has it)
    int sortCapacity;

    // The CPU's contacts in the solver, as they went up.
    int* cpuContactIds;
    int cpuContactCapacity;
    int solvedCpuContacts;

    int hitCount, motionCount, wakeCount;
    float slowestMotion;  // (as asked for, and as it is for not too many)
    float motionSpeed;

    uint64_t waitTicks;
    uint64_t paceTicks;  // b3World_SetGpuPace
    float paceMs;
    bool paced;  // this step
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

static void reserveBodies( b3World* world, int count )
{
    b3GpuWorld* gpu = world->gpu;
    int old = gpu->bodyCapacity;
    if ( count > old )
    {
        int capacity = growCapacity( old, count );
        world->gpuTouched.bodies = growArray( world->gpuTouched.bodies, old, capacity, 1, 0 );
        world->gpuTouched.stale = growArray( world->gpuTouched.stale, old, capacity, sizeof( b3AtomicInt ), 0 );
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

static uint32_t powerOfTwo( uint32_t atLeast )
{
    uint32_t size = 1024;
    while ( size < atLeast )
    {
        size *= 2;
    }
    return size;
}

// The grid's cells, then a sum for each 256 of them, and for each 256 of those.
static uint32_t gridCells( const b3GpuWorld* gpu )
{
    return powerOfTwo( 2 * (uint32_t)gpu->shapeCapacity );
}
static uint32_t gridWords( const b3GpuWorld* gpu )
{
    uint32_t cells = gridCells( gpu );
    uint32_t blocks = cells >> 8, tops = ( blocks + 255 ) >> 8;
    // (and what the last sum writes past them)
    return cells + blocks + tops + 8;
}

// (where each region's contacts of each color start: the same. The shaders' stretchCount)
static int listStride( const b3GpuWorld* gpu )
{
    return b3MaxInt( gpu->contactCapacity, b3MaxInt( gpu->shapeCapacity, gpu->bodyCapacity ) );
}
// (sort_regions.slang: how many of each digit each block of 64 has)
static uint32_t digitCells( int count )
{
    return ( 16 * ( ( (uint32_t)count + 63 ) / 64 ) + 256 ) & ~255u;
}
static uint32_t stretchCells( int regionCount )
{
    return ( 2 * COLOR_COUNT * (uint32_t)b3MaxInt( regionCount, 1 ) + 256 ) & ~255u;
}
static uint32_t stretchWords( int regionCount )
{
    uint32_t cells = stretchCells( regionCount );
    uint32_t blocks = cells >> 8, tops = ( blocks + 255 ) >> 8;
    return cells + blocks + tops + 8;
}

// --- hulls ---

// In float4s: the center and the inner radius, the counts, the points (with an edge that starts there), the
// planes, each pair of half-edges (its point, direction and the normals beside it: three), then the
// half-edges (next, origin and face in a word) and the faces' first edges (a byte each).
static uint32_t packHull( b3GpuWorld* gpu, const b3HullData* hull, bool* largeFaces )
{
    int V = hull->vertexCount, F = hull->faceCount, E = hull->edgeCount;
    uint32_t vectors = (uint32_t)( 2 + V + F + 3 * ( E / 2 ) + ( E + 3 ) / 4 + ( F + 15 ) / 16 );
    uint32_t needed = gpu->hullWordCount + 4 * vectors;
    if ( needed > gpu->hullWordCapacity )
    {
        int capacity = growCapacity( (int)gpu->hullWordCapacity, (int)needed );
        gpu->hullWords = growArray( gpu->hullWords, (int)gpu->hullWordCapacity, capacity, 4, 0 );
        gpu->hullWordCapacity = (uint32_t)capacity;
    }
    uint32_t offset = gpu->hullWordCount / 4;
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

// (hulls that shapes no longer use keep their place until the GPU step is made again)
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
        // (or another hull now is where that one was)
        gpu->hullCount += entry->hull == NULL ? 1 : 0;
        entry->hull = hull;
        entry->hash = hull->hash;
        entry->offset = packHull( gpu, hull, &entry->largeFaces );
    }
    return entry;
}

static void lap( b3GpuWorld* gpu, const char* name )
{
    if ( gpu->printTimes == false )
    {
        return;
    }
    int i = 0;
    while ( i < gpu->lapCount && strcmp( gpu->laps[i].name, name ) != 0 )
    {
        i += 1;
    }
    if ( i == gpu->lapCount )
    {
        if ( i == (int)( sizeof( gpu->laps ) / sizeof( gpu->laps[0] ) ) )
        {
            return;
        }
        gpu->laps[gpu->lapCount++].name = name;
    }
    gpu->laps[i].ms += gpu->lapTicks != 0 ? b3GetMilliseconds( gpu->lapTicks ) : 0.0f;
    gpu->lapTicks = b3GetTicks();
}

// --- what Box3D tells ---

void b3GpuBodyMade( b3World* world, int bodyId )
{
    reserveBodies( world, bodyId + 1 );
    world->gpuTouched.bodies[bodyId] = 1;
    b3AtomicStoreInt( world->gpuTouched.stale + bodyId, 0 );
}

void b3GpuBodyWoke( b3World* world, int bodyId )
{
    world->gpuTouched.bodies[bodyId] = 1;
    b3AtomicStoreInt( world->gpuTouched.stale + bodyId, 0 );
    int shapeId = world->bodies.data[bodyId].headShapeId;
    while ( shapeId != B3_NULL_INDEX )
    {
        world->gpuTouched.shapes[shapeId] |= b3_gpuTouchBounds | SHAPE_WOKE;
        shapeId = world->shapes.data[shapeId].nextShapeId;
    }
    world->gpu->shapesWoke = true;
    world->gpu->woke = true;
}

void b3GpuShapeMade( b3World* world, int shapeId )
{
    reserveShapes( world, shapeId + 1 );
    world->gpuTouched.shapes[shapeId] = b3_gpuTouchShape | b3_gpuTouchBounds | b3_gpuNewShape;
    world->gpu->treeDue[shapeId] = 0;
}

// Calls for each byte that isn't zero.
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
    {
        return KIND_NONE;
    }
    if ( ( shape->flags & b3_enableContactEvents ) != 0 )
    {
        return KIND_CPU;
    }
    if ( isConvex( shape->type ) )
    {
        return KIND_CONVEX;
    }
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

// --- to and from Box3D's structs ---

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
        // (the same for all points)
        g.offset = b3Sub( p->anchorB, p->anchorA );
    }
    memcpy( out, &g, sizeof( g ) );
}

static void unpackManifold( b3Manifold* m, const GpuManifold* g )
{
    *m = ( b3Manifold ){ 0 };
    m->normal = g->normal;
    m->twistImpulse = g->twistImpulse;
    m->frictionImpulse = g->frictionImpulse;
    m->rollingImpulse = g->rollingImpulse;
    m->pointCount = b3MinInt( (int)g->pointCount, B3_MAX_MANIFOLD_POINTS );
    for ( int i = 0; i < m->pointCount; ++i )
    {
        const GpuManifoldPoint* p = g->points + i;
        m->points[i] = ( b3ManifoldPoint ){
            .anchorA = p->anchorA,
            .anchorB = b3Add( p->anchorA, g->offset ),
            .separation = p->separation,
            .normalImpulse = g->normalImpulse[i],
            .totalNormalImpulse = g->totalNormalImpulse[i],
            .normalVelocity = g->normalVelocity[i],
            .baseSeparation = p->baseSeparation,
            .featureId = p->featureId,
            .triangleIndex = B3_NULL_INDEX,
            .persisted = true,
        };
    }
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
    p.localCenter = sim->localCenter;
    p.linearDamping = sim->linearDamping;
    p.angularDamping = sim->angularDamping;
    p.gravityScale = sim->gravityScale;
    p.sleepSpeed = -1.0f;
    p.fastMotion = FLT_MAX;
    // (an asleep one is as good as static)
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

// A shape whose box only the CPU can make.
static bool hasCpuShape( const b3World* world, const b3Body* body )
{
    for ( int id = body->headShapeId; id != B3_NULL_INDEX; id = world->shapes.data[id].nextShapeId )
    {
        const b3Shape* shape = world->shapes.data + id;
        if ( shape->proxyKey != B3_NULL_INDEX && isConvex( shape->type ) == false )
        {
            return true;
        }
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

// (of the last step on the GPU, NULL for a body that wasn't in it)
static b3GpuPose* findResult( const b3GpuWorld* gpu, int bodyId )
{
    b3GpuPose* results = gpu->results[gpu->current].mapped;
    return results != NULL && results[bodyId].step == gpu->resultStep ? results + bodyId : NULL;
}

// A body the CPU may have changed: what goes up of it, if it did. Where it is is also written down as if the
// last step had left it there, for what looks at the state before this one.
static bool packBody( b3World* world, int id, GpuBodyPose* pose, GpuBodyProps* props, bool* propsChanged )
{
    b3GpuWorld* gpu = world->gpu;
    const b3Body* body = world->bodies.data + id;
    bool isAwake = body->setIndex == b3_awakeSet;
    if ( isAwake )
    {
        B3_GPU_SYNC_BODY( world, id );
    }
    const b3BodySim* sim = b3GetSolverSet( world, body->setIndex )->bodySims.data + body->localIndex;
    *props = makeProps( body, sim );
    *propsChanged = memcmp( gpu->props + id, props, sizeof( *props ) ) != 0;
    if ( *propsChanged )
    {
        gpu->props[id] = *props;
        // (the GPU forgets them with the step)
        gpu->props[id].force = b3Vec3_zero;
        gpu->props[id].torque = b3Vec3_zero;
    }
    *pose = makePose( world, body, sim );
    if ( isAwake == false )
    {
        return true;
    }
    const b3GpuPose* known = findResult( gpu, id );
    b3GpuPose now = { sim->transform.q, sim->transform.p, gpu->step - 1, pose->v, pose->sleepTime, pose->w, pose->flags };
    if ( *propsChanged == false && known != NULL && memcmp( known, &now, sizeof( now ) ) == 0 )
    {
        return false;
    }
    memcpy( (b3GpuPose*)gpu->results[gpu->current].mapped + id, &now, sizeof( now ) );
    return true;
}

// What was touched, to be packed; and whether other bodies are awake than before.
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
        {
            continue;
        }
        touched[id] = 0;
        gpu->awakeChanged = gpu->awakeChanged || isAwake != ( gpu->listed[id] != 0 );
        gpu->listed[id] = isAwake ? 1 : 0;
        if ( there )
        {
            gpu->dirtyBodies[gpu->dirtyCount++] = id;
        }
    }
}

// The dirty bodies, then the contacts that the CPU collides: it needs their bodies.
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
    // (which list the next contact is in, and where)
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

static GpuShape makeShape( b3World* world, int shapeId, bool isNew )
{
    b3GpuWorld* gpu = world->gpu;
    const b3Shape* shape = world->shapes.data + shapeId;
    GpuShape s = { 0 };
    s.type = (uint32_t)shape->type;
    s.id = (uint32_t)shapeId;
    s.body = (uint32_t)shape->bodyId;
    s.group = shape->filter.groupIndex;
    s.category = shape->filter.categoryBits;
    s.mask = shape->filter.maskBits;
    s.born = isNew ? gpu->step : 0;
    s.changed = gpu->step;
    s.margin = shape->aabbMargin;
    s.fastMotion = FLT_MAX;
    s.flags = gpu->shapeKinds[shapeId] != KIND_CONVEX ? SHAPE_NO_PAIRS : 0;
    if ( shape->id != shapeId || shape->proxyKey == B3_NULL_INDEX || isConvex( shape->type ) == false )
    {
        s.flags = SHAPE_NO_PAIRS;
        return s;
    }
    s.flags |= SHAPE_BOUNDED;
    const b3SurfaceMaterial* material = b3GetShapeMaterials( shape );
    s.friction = material->friction;
    s.restitution = material->restitution;
    s.rollingResistance = material->rollingResistance;
    s.tangentVelocity = material->tangentVelocity;
    gpu->restitution = gpu->restitution || s.restitution > 0.0f;
    if ( shape->type == b3_sphereShape )
    {
        s.c1 = s.c2 = shape->sphere.center;
        s.radius = s.rollingRadius = shape->sphere.radius;
    }
    else if ( shape->type == b3_capsuleShape )
    {
        s.c1 = shape->capsule.center1;
        s.c2 = shape->capsule.center2;
        s.radius = s.rollingRadius = shape->capsule.radius;
    }
    else
    {
        const HullEntry* hull = addHull( gpu, shape->hull );
        s.c1 = shape->hull->aabb.lowerBound;
        s.c2 = shape->hull->aabb.upperBound;
        s.hull = hull->offset;
        s.rollingRadius = 0.25f * shape->hull->innerRadius;
        s.flags |= hull->largeFaces ? SHAPE_LARGE_FACES : 0;
    }
    s.fastMotion = world->bodies.data[shape->bodyId].safetyFactor * b3ComputeShapeMinExtent( shape, shape->localCentroid );
    bool recycle = ( shape->flags & b3_enableSpeculative ) != 0 &&
                   ( world->bodies.data[shape->bodyId].flags & b3_enableContactRecycling ) != 0;
    s.flags |= recycle ? SHAPE_CAN_RECYCLE : 0;
    s.flags |= ( shape->flags & b3_enableHitEvents ) != 0 ? SHAPE_HIT_EVENTS : 0;
    return s;
}

// The largest shapes get by without the grid, so that its cells are as large as the rest needs. (Sizes are
// counted by quarters of an octave: a float's exponent and two bits more, from 2^-32 on.)
#define MOST_LARGE_SHAPES 48
#define SIZE_BUCKET_SHIFT 21
#define FIRST_SIZE_BUCKET ( ( 127 - 32 ) << 2 )
static int bucketOf( const b3AABB* box )
{
    b3Vec3 size = b3Sub( box->upperBound, box->lowerBound );
    float extent = b3MaxFloat( size.x, b3MaxFloat( size.y, size.z ) );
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
    // (where the next one starts, and a little more for the rounding)
    int32_t bits = ( bucket + 1 + FIRST_SIZE_BUCKET ) << SIZE_BUCKET_SHIFT;
    float size;
    memcpy( &size, &bits, 4 );
    // (half of it)
    return 0.5005f * size;
}

// --- what the CPU reads ---

// The box as the GPU has it, unless the CPU changed it since.
static b3AABB currentBox( const b3World* world, int shapeId )
{
    const GpuAabb* box = (const GpuAabb*)world->gpu->boxesOut.mapped + shapeId;
    if ( ( world->gpuTouched.shapes[shapeId] & b3_gpuTouchBounds ) != 0 )
    {
        return world->fatAABBs.data[shapeId];
    }
    return ( b3AABB ){ box->lower, box->upper };
}

// A body's structs from one of its results. The boxes are what they are at this pose.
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
        world->fatAABBs.data[id] = currentBox( world, id );
    }
}

static void pauseThread( void )
{
#if defined( _M_X64 ) || defined( __x86_64__ )
    _mm_pause();
#endif
}

void b3GpuSyncBody( b3World* world, int bodyId )
{
    // (1: out of date. 2: someone is at it)
    b3AtomicInt* stale = world->gpuTouched.stale + bodyId;
    if ( b3AtomicCompareExchangeInt( stale, 1, 2 ) == false )
    {
        while ( b3AtomicLoadInt( stale ) == 2 )
        {
            pauseThread();
        }
        return;
    }
    b3Body* body = world->bodies.data + bodyId;
    const b3GpuPose* result = findResult( world->gpu, bodyId );
    if ( body->id == bodyId && body->setIndex == b3_awakeSet && result != NULL )
    {
        applyResult( world, body, result );
    }
    b3AtomicStoreInt( stale, 0 );
}

void b3GpuSyncTrees( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    while ( b3AtomicCompareExchangeInt( &gpu->treeLock, 0, 1 ) == false )
    {
        pauseThread();
    }
    if ( b3AtomicLoadInt( &world->gpuTouched.treesStale ) != 0 )
    {
        b3BroadPhase* bp = &world->broadPhase;
        const GpuAabb* boxes = gpu->boxesOut.mapped;
        int count = b3MinInt( world->shapes.count, (int)( gpu->boxesOut.size / sizeof( GpuAabb ) ) );
        for ( int id = 0; id < count; ++id )
        {
            if ( boxes[id].moved <= gpu->treeStep && gpu->treeDue[id] == 0 )
            {
                continue;
            }
            gpu->treeDue[id] = 0;
            const b3Shape* shape = world->shapes.data + id;
            if ( shape->id != id || shape->proxyKey == B3_NULL_INDEX || B3_PROXY_TYPE( shape->proxyKey ) == b3_staticBody )
            {
                continue;
            }
            b3AABB box = currentBox( world, id );
            world->fatAABBs.data[id] = box;
            b3AABB known = b3DynamicTree_GetAABB( bp->trees + B3_PROXY_TYPE( shape->proxyKey ), B3_PROXY_ID( shape->proxyKey ) );
            if ( b3AABB_Contains( known, box ) == false )
            {
                b3BroadPhase_MarkProxyMoved( bp, shape->proxyKey, box );
            }
        }
        // (a box says in which step it is news: the one after that it changed in)
        gpu->treeStep = gpu->resultStep + 1;
        b3DynamicTree_Refit( bp->trees + b3_kinematicBody );
        b3DynamicTree_Refit( bp->trees + b3_dynamicBody );
        b3AtomicStoreInt( &world->gpuTouched.treesStale, 0 );
    }
    b3AtomicStoreInt( &gpu->treeLock, 0 );
}

static void syncBodies( b3World* world )
{
    if ( world->gpuTouched.stale == NULL )
    {
        return;
    }
    const b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    for ( int i = 0; i < awakeSet->bodySims.count; ++i )
    {
        B3_GPU_SYNC_BODY( world, awakeSet->bodySims.data[i].bodyId );
    }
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
    b3GpuWorld* gpu = world->gpu;
    world->gpuTouched.eventsDue = false;
    const b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    b3Array_Resize( world->bodyMoveEvents, awakeSet->bodySims.count );
    int count = 0;
    for ( int i = 0; i < awakeSet->bodySims.count; ++i )
    {
        int id = awakeSet->bodySims.data[i].bodyId;
        const b3GpuPose* r = findResult( gpu, id );
        if ( r == NULL )
        {
            // (it came, or woke up, since the step)
            continue;
        }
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

// --- on and off the GPU ---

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

static bool isGpuContact( const b3World* world, int contactId )
{
    const b3Contact* contact = world->contacts.data + contactId;
    const uint8_t* kinds = world->gpu->shapeKinds;
    return kinds[contact->shapeIdA] == KIND_CONVEX && kinds[contact->shapeIdB] == KIND_CONVEX;
}

// Awake contacts go, as with b3DestroyContact, without end events. Many at once: one by one they would be
// looked up all over the memory, a heap's in half a second. (ids in ascending order)
static void removeContacts( b3World* world, const int* ids, int count )
{
    if ( count < world->contacts.count / 8 )
    {
        for ( int i = 0; i < count; ++i )
        {
            b3Contact* contact = world->contacts.data + ids[i];
            contact->flags &= ~b3_contactEnableContactEvents;
            b3DestroyContact( world, contact, false );
        }
        return;
    }

    b3Contact* contacts = world->contacts.data;
    int slotCount = world->contacts.count;
    uint8_t* gone = b3AllocZero( (size_t)slotCount );
    // (backwards: the ids are given out again from the last one freed)
    for ( int i = count - 1; i >= 0; --i )
    {
        b3Contact* contact = contacts + ids[i];
        gone[ids[i]] = 1;
        if ( contact->colorIndex != B3_NULL_INDEX && contact->colorIndex != B3_OVERFLOW_INDEX )
        {
            b3BitSet* bodies = &world->constraintGraph.colors[contact->colorIndex].bodySet;
            b3ClearBit( bodies, (uint32_t)contact->edges[0].bodyId );
            b3ClearBit( bodies, (uint32_t)contact->edges[1].bodyId );
        }
        b3ResizeContactManifolds( world, contact, 0 );
        contact->contactId = B3_NULL_INDEX;
        contact->setIndex = B3_NULL_INDEX;
        contact->colorIndex = B3_NULL_INDEX;
        contact->localIndex = B3_NULL_INDEX;
        contact->islandId = B3_NULL_INDEX;
        contact->islandIndex = B3_NULL_INDEX;
        b3FreeId( &world->contactIdPool, ids[i] );
    }

    // The lists they were in, without them.
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        b3GraphColor* color = world->constraintGraph.colors + i;
        int kept = 0;
        for ( int j = 0; j < color->convexContacts.count; ++j )
        {
            int id = color->convexContacts.data[j];
            if ( gone[id] == 0 )
            {
                contacts[id].localIndex = kept;
                color->convexContacts.data[kept++] = id;
            }
        }
        color->convexContacts.count = kept;
        kept = 0;
        for ( int j = 0; j < color->contacts.count; ++j )
        {
            b3ContactSpec spec = color->contacts.data[j];
            if ( gone[spec.contactId] == 0 )
            {
                contacts[spec.contactId].localIndex = kept;
                color->contacts.data[kept++] = spec;
            }
        }
        color->contacts.count = kept;
    }
    b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    int keptIndices = 0;
    for ( int i = 0; i < awakeSet->contactIndices.count; ++i )
    {
        int id = awakeSet->contactIndices.data[i];
        if ( gone[id] == 0 )
        {
            contacts[id].localIndex = keptIndices;
            awakeSet->contactIndices.data[keptIndices++] = id;
        }
    }
    awakeSet->contactIndices.count = keptIndices;
    for ( int i = 0; i < awakeSet->islandSims.count; ++i )
    {
        b3Island* island = world->islands.data + awakeSet->islandSims.data[i].islandId;
        int kept = 0;
        for ( int j = 0; j < island->contacts.count; ++j )
        {
            b3ContactLink link = island->contacts.data[j];
            if ( gone[link.contactId] == 0 )
            {
                contacts[link.contactId].islandIndex = kept;
                island->contacts.data[kept++] = link;
            }
        }
        island->constraintRemoveCount += island->contacts.count - kept;
        island->contacts.count = kept;
    }

    // The bodies' lists and the set of pairs are made again, of those that stay.
    for ( int i = 0; i < world->bodies.count; ++i )
    {
        world->bodies.data[i].headContactKey = B3_NULL_INDEX;
        world->bodies.data[i].contactCount = 0;
    }
    b3ClearSet( &world->broadPhase.pairSet );
    for ( int i = 0; i < slotCount; ++i )
    {
        b3Contact* contact = contacts + i;
        if ( contact->contactId != i )
        {
            continue;
        }
        b3AddKey( &world->broadPhase.pairSet, b3ShapePairKey( contact->shapeIdA, contact->shapeIdB, contact->childIndex ) );
        for ( int side = 0; side < 2; ++side )
        {
            b3Body* body = world->bodies.data + contact->edges[side].bodyId;
            int key = ( i << 1 ) | side;
            contact->edges[side].prevKey = B3_NULL_INDEX;
            contact->edges[side].nextKey = body->headContactKey;
            if ( body->headContactKey != B3_NULL_INDEX )
            {
                contacts[body->headContactKey >> 1].edges[body->headContactKey & 1].prevKey = key;
            }
            body->headContactKey = key;
            body->contactCount += 1;
        }
    }
    b3Free( gone, (size_t)slotCount );
}

// The awake contacts of convex shapes go to the GPU, and are the CPU's no longer.
static int compareIds( const void* a, const void* b )
{
    int x = *(const int*)a, y = *(const int*)b;
    return x < y ? -1 : x > y ? 1 : 0;
}

// (ids has room for all of countAwakeContacts. In ascending order)
static int listGpuContacts( b3World* world, int* ids, int most )
{
    int count = 0;
    if ( most > world->contacts.count / 16 )
    {
        for ( int i = 0; i < world->contacts.count; ++i )
        {
            const b3Contact* contact = world->contacts.data + i;
            if ( contact->contactId == i && contact->setIndex == b3_awakeSet && isGpuContact( world, i ) )
            {
                ids[count++] = i;
            }
        }
        return count;
    }
    // (a few among the slots of a heap that came to the GPU: where they are listed)
    const b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    for ( int i = 0; i < awakeSet->contactIndices.count; ++i )
    {
        ids[count++] = awakeSet->contactIndices.data[i];
    }
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        const b3GraphColor* color = world->constraintGraph.colors + i;
        for ( int j = 0; j < color->convexContacts.count; ++j )
        {
            ids[count++] = color->convexContacts.data[j];
        }
        for ( int j = 0; j < color->contacts.count; ++j )
        {
            ids[count++] = color->contacts.data[j].contactId;
        }
    }
    int kept = 0;
    for ( int i = 0; i < count; ++i )
    {
        if ( isGpuContact( world, ids[i] ) )
        {
            ids[kept++] = ids[i];
        }
    }
    qsort( ids, (size_t)kept, sizeof( int ), &compareIds );
    return kept;
}

static bool handOverContacts( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    int jointCount;
    int most = countAwakeContacts( world, &jointCount );
    gpu->woke = false;
    if ( most == 0 )
    {
        return true;
    }
    int* ids = b3Alloc( (size_t)most * sizeof( int ) );
    int kept = listGpuContacts( world, ids, most ), manifoldCount = 0;
    for ( int i = 0; i < kept; ++i )
    {
        manifoldCount += world->contacts.data[ids[i]].manifoldCount > 0 ? 1 : 0;
    }

    GpuDevice* d = gpu->device;
    B3_ASSERT( gpu->seedCount == 0 );
    bool ok = gpuReserve( d, &gpu->seedUpload, GPU_UPLOAD, (uint64_t)kept * sizeof( GpuContact ), false ) &&
              gpuReserve( d, &gpu->seedManifoldUpload, GPU_UPLOAD, (uint64_t)manifoldCount * sizeof( GpuManifold ), false );
    for ( int i = 0; i < kept && ok; ++i )
    {
        const b3Contact* contact = world->contacts.data + ids[i];
        GpuContact seed = { .shapeA = (uint32_t)contact->shapeIdA, .shapeB = (uint32_t)contact->shapeIdB };
        if ( contact->manifoldCount > 0 )
        {
            int color = contact->colorIndex;
            seed.state = STATE_TOUCHING;
            // (the last ones are for static bodies: they get another, for fewer colors in all)
            seed.state |= 0 <= color && color < B3_DYNAMIC_COLOR_COUNT ? (uint32_t)( color + 1 ) << STATE_COLOR_SHIFT : 0;
            seed.manifold = (uint32_t)gpu->seedManifoldCount;
            packManifold( (GpuManifold*)gpu->seedManifoldUpload.mapped + gpu->seedManifoldCount, contact->manifolds );
            gpu->seedManifoldCount += 1;
        }
        memcpy( (GpuContact*)gpu->seedUpload.mapped + gpu->seedCount, &seed, sizeof( seed ) );
        gpu->seedCount += 1;
    }
    if ( ok )
    {
        removeContacts( world, ids, kept );
    }
    b3Free( ids, (size_t)most * sizeof( int ) );
    return ok;
}

// The world as it is goes up with this step.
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
    gpu->cellSize = 0.0f;

    // (the hulls again, without those no longer used)
    if ( gpu->hulls != NULL )
    {
        memset( gpu->hulls, 0, (size_t)gpu->hullTableSize * sizeof( HullEntry ) );
        memset( gpu->hullWords, 0, (size_t)gpu->hullWordCount * 4 );
    }
    gpu->hullCount = 0;
    gpu->hullWordCount = 0;
    gpu->hullWordsUploaded = 0;

    gpu->restitution = false;
    gpu->seedCount = 0;
    gpu->seedManifoldCount = 0;
    gpu->resetPool = true;
    gpu->findAll = true;
    gpu->poolHigh = 0;
    gpu->poolFree = 0;
    gpu->colorLimit = OVERFLOW_COLOR;
    gpu->regionColorLimit = OVERFLOW_COLOR;
    gpu->colorRounds = 24;
    gpu->useRegions = false;
    memset( gpu->colorSizes, 0, sizeof( gpu->colorSizes ) );
    memset( gpu->betweenSizes, 0, sizeof( gpu->betweenSizes ) );
    gpu->motionSpeed = gpu->slowestMotion;
    gpu->wakeCount = 0;
    // (islands no longer know their contacts)
    world->splitIslandId = B3_NULL_INDEX;
    gpu->active = true;
    if ( handOverContacts( world ) == false )
    {
        return false;
    }
    gpu->contactCapacity = b3MaxInt( gpu->contactCapacity, gpu->seedCount + gpu->seedCount / 2 + 4096 );
    return true;
}

// The CPU looks for all contacts again.
static void findAllOnCpu( b3World* world )
{
    for ( int i = 0; i < world->shapes.count; ++i )
    {
        const b3Shape* shape = world->shapes.data + i;
        if ( shape->id == i && shape->proxyKey != B3_NULL_INDEX && B3_PROXY_TYPE( shape->proxyKey ) != b3_staticBody )
        {
            b3BroadPhase_MarkProxyMovedSerial( &world->broadPhase, shape->proxyKey );
        }
    }
}

// What woke looks for contacts on the CPU too: those with static shapes didn't come back from the GPU while it slept
// (takeBack), and what moved next to it then wasn't found.
static void findWokenOnCpu( b3World* world )
{
    uint8_t* touched = world->gpuTouched.shapes;
    for ( int i = 0; i < world->shapes.count; ++i )
    {
        if ( ( touched[i] & SHAPE_WOKE ) == 0 )
        {
            continue;
        }
        touched[i] &= (uint8_t)~SHAPE_WOKE;
        const b3Shape* shape = world->shapes.data + i;
        if ( shape->id == i && shape->proxyKey != B3_NULL_INDEX && B3_PROXY_TYPE( shape->proxyKey ) != b3_staticBody )
        {
            b3BroadPhase_MarkProxyMovedSerial( &world->broadPhase, shape->proxyKey );
        }
    }
    world->gpu->shapesWoke = false;
}

// The GPU gave up: the CPU goes on from the last step it finished, without the warm starts it had. (A step that is
// on its way ends without anything having moved.)
static void giveUp( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu->lost == false )
    {
        b3Log( "GPU physics: the device was lost or is out of memory, going on on the CPU" );
    }
    gpu->lost = true;
    if ( gpu->active )
    {
        gpu->active = false;
        syncBodies( world );
        // (the trees may be in use)
        gpu->cpuFindsAll = true;
    }
}

static void bindWorld( b3GpuWorld* gpu, int paramsSlot )
{
    GpuDevice* d = gpu->device;
    GpuBuffer params = gpu->params;
    params.address += (uint64_t)paramsSlot * 256;
    gpuBindParams( d, &params );
    const GpuBuffer* buffers[24] = {
        &gpu->bodies, &gpu->states, &gpu->masses, &gpu->bodyProps, &gpu->shapes, &gpu->aabbs, &gpu->contacts,
        &gpu->contactStates, &gpu->manifolds, &gpu->constraints, &gpu->frictionConstraints, &gpu->lists, &gpu->counters,
        [16] = &gpu->pool, &gpu->grid, &gpu->pairTable, &gpu->bodyColors, &gpu->claims, &gpu->colorContacts,
        &gpu->unpushed, &gpu->impulses,
    };
    for ( int i = 0; i < 24; ++i )
    {
        if ( buffers[i] != NULL && buffers[i]->resource != NULL )
        {
            gpuBindStorage( d, i, buffers[i] );
        }
    }
}

static uint32_t groupsOf( uint32_t count )
{
    return ( count + 63 ) / 64;
}

static void clearBuffer( GpuDevice* d, const GpuBuffer* buffer, uint32_t words )
{
    gpuBindStorage( d, 14, buffer );
    gpuPush( d, words, 0, 0, 0 );
    gpuDispatch( d, KERNEL_clearWords, groupsOf( ( words + 15 ) / 16 ) );
}

// A contact as the CPU has it, from what the GPU had.
static void takeBack( b3World* world, const GpuKeptContact* kept )
{
    int shapeIdA = (int)kept->shapeA, shapeIdB = (int)kept->shapeB;
    // (shapes that came or went since the step look for contacts again)
    const uint8_t* touched = world->gpuTouched.shapes;
    if ( ( ( touched[shapeIdA] | touched[shapeIdB] ) & b3_gpuNewShape ) != 0 )
    {
        return;
    }
    b3Shape* shapeA = world->shapes.data + shapeIdA;
    b3Shape* shapeB = world->shapes.data + shapeIdB;
    if ( b3ContainsKey( &world->broadPhase.pairSet, b3ShapePairKey( shapeIdA, shapeIdB, 0 ) ) ||
         b3ShouldCreatePair( world, shapeIdA, shapeIdB ) == false )
    {
        return;
    }
    b3Body* bodyA = world->bodies.data + shapeA->bodyId;
    b3Body* bodyB = world->bodies.data + shapeB->bodyId;
    if ( bodyA->setIndex != b3_awakeSet && bodyB->setIndex != b3_awakeSet )
    {
        // (both fell asleep: they would have to wake to find it)
        if ( bodyA->setIndex == b3_staticSet || bodyB->setIndex == b3_staticSet )
        {
            return;
        }
    }
    b3CreateContact( world, shapeA, shapeB, 0 );

    bool touching = ( kept->state & STATE_TOUCHING ) != 0 && kept->manifold.pointCount > 0;
    bool asleep = bodyA->setIndex >= b3_firstSleepingSet || bodyB->setIndex >= b3_firstSleepingSet;
    b3Contact* contact = world->contacts.data + ( bodyA->headContactKey >> 1 );
    if ( touching == false || asleep )
    {
        return;
    }
    const b3SurfaceMaterial* a = b3GetShapeMaterials( shapeA );
    const b3SurfaceMaterial* b = b3GetShapeMaterials( shapeB );
    contact->friction = b3DefaultFrictionCallback( a->friction, 0, b->friction, 0 );
    contact->restitution = b3DefaultRestitutionCallback( a->restitution, 0, b->restitution, 0 );
    b3ResizeContactManifolds( world, contact, 1 );
    unpackManifold( contact->manifolds, &kept->manifold );
    // (as b3EndCollide does for one that starts touching, without its event)
    contact->flags |= b3_simTouchingFlag | b3_contactTouchingFlag;
    b3LinkContact( world, contact );
    int localIndex = contact->localIndex;
    b3AddContactToGraph( world, contact );
    b3RemoveNonTouchingContact( world, b3_awakeSet, localIndex );
}

void b3GpuLeave( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu == NULL || gpu->active == false )
    {
        return;
    }
    b3GpuSyncAll( world );
    B3_GPU_WRITE_MOVE_EVENTS( world );
    GpuDevice* d = gpu->device;
    int count = gpu->poolHigh - gpu->poolFree;
    if ( count > 0 )
    {
        if ( gpuReserve( d, &gpu->keptOut, GPU_READBACK, (uint64_t)count * sizeof( GpuKeptContact ), false ) == false )
        {
            giveUp( world );
            return;
        }
        gpuBegin( d );
        bindWorld( gpu, 0 );
        gpuDispatch( d, KERNEL_clearCounters, COUNTER_COUNT / 64 );
        gpuBarrier( d );
        gpuBindStorage( d, 14, &gpu->keptOut );
        gpuPush( d, (uint32_t)gpu->poolHigh, 0, 0, 0 );
        gpuDispatch( d, KERNEL_storeContacts, groupsOf( (uint32_t)gpu->poolHigh ) );
        gpuFetch( d, &gpu->keptOut, (uint64_t)count * sizeof( GpuKeptContact ) );
        gpuSubmit( d );
        if ( gpuWait( d ) == false )
        {
            giveUp( world );
            return;
        }
        const GpuKeptContact* kept = gpu->keptOut.mapped;
        for ( int i = 0; i < count; ++i )
        {
            takeBack( world, kept + i );
        }
    }
    gpu->active = false;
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
        int count = gpu->poolHigh - gpu->poolFree;
        counters->contactCount += count;
        counters->awakeContactCount += count;
        counters->recycledContactCount += gpu->stats.recycled;
        for ( int i = 0; i < COLOR_COUNT; ++i )
        {
            // (the GPU has some more colors)
            int color = i == OVERFLOW_COLOR ? B3_OVERFLOW_INDEX : b3MinInt( i, B3_OVERFLOW_INDEX - 1 );
            counters->colorCounts[color] += gpu->colorSizes[i];
        }
    }
}

void b3GpuForget( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu != NULL )
    {
        gpu->active = false;
        gpu->motionCount = 0;
        gpu->wakeCount = 0;
        reserveBodies( world, world->bodies.count );
        reserveShapes( world, world->shapes.count );
        memset( world->gpuTouched.stale, 0, (size_t)gpu->bodyCapacity * sizeof( b3AtomicInt ) );
        b3AtomicStoreInt( &world->gpuTouched.treesStale, 0 );
        world->gpuTouched.eventsDue = false;
        gpu->cpuFindsAll = false;
    }
}

bool b3GpuIsActive( const b3World* world )
{
    return world->gpu != NULL && world->gpu->active;
}

bool b3GpuIsStepping( const b3World* world )
{
    return world->gpu != NULL && world->gpu->stepping;
}

bool b3GpuLeavesPairs( const b3World* world )
{
    return world->gpu->kindCounts[KIND_FIXED] > 0;
}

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

// --- the step ---

// Once most bodies are at rest the CPU gets the world for a moment, to put to sleep what can.
static bool mayRest( const b3World* world, uint32_t step )
{
    const b3GpuWorld* gpu = world->gpu;
    // (those that never sleep don't count: the others may, if they don't touch)
    return world->enableSleep && step >= gpu->nextRest && step % 16 == 0 && gpu->restingCount > 0 &&
           gpu->movingCount <= gpu->restingCount / 20;
}
static bool wantsRest( const b3World* world )
{
    // (a pile sleeps as a whole or not at all, and the way to the CPU and back is long: only for half of them)
    const b3GpuWorld* gpu = world->gpu;
    return mayRest( world, gpu->step ) && gpu->restfulCount >= b3GetSolverSet( world, b3_awakeSet )->bodySims.count / 2;
}
// All islands in which every body has rested long enough. (The CPU's own steps would do the same, but a pile on
// the edge of rest doesn't stay there: another solver's step moves some body in it a little.)
static void sleepRestful( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    b3SolverSet* awakeSet = b3GetSolverSet( world, b3_awakeSet );
    int before = awakeSet->bodySims.count;
    int count = awakeSet->islandSims.count;
    int* ids = b3Alloc( (size_t)b3MaxInt( count, 1 ) * sizeof( int ) );
    for ( int i = 0; i < count; ++i )
    {
        ids[i] = awakeSet->islandSims.data[i].islandId;
    }
    // (they are as they were when the GPU got the world, and what touched since: first apart what parted)
    for ( int i = 0; i < count; ++i )
    {
        if ( world->islands.data[ids[i]].constraintRemoveCount > 0 )
        {
            b3SplitIsland( world, ids[i] );
        }
    }
    b3Free( ids, (size_t)b3MaxInt( count, 1 ) * sizeof( int ) );
    awakeSet = b3GetSolverSet( world, b3_awakeSet );
    // (backwards: one that sleeps leaves its place to the last)
    for ( int i = awakeSet->islandSims.count - 1; i >= 0; --i )
    {
        const b3Island* island = world->islands.data + awakeSet->islandSims.data[i].islandId;
        bool rests = true;
        for ( int j = 0; j < island->bodies.count && rests; ++j )
        {
            rests = world->bodies.data[island->bodies.data[j]].sleepTime >= B3_TIME_TO_SLEEP;
        }
        if ( rests )
        {
            b3TrySleepIsland( world, island->islandId );
            awakeSet = b3GetSolverSet( world, b3_awakeSet );
        }
    }
    // (when that wasn't much the next try is later)
    bool helped = awakeSet->bodySims.count <= before * 3 / 4;
    gpu->restSteps = (uint32_t)( helped ? 0 : b3ClampInt( 2 * (int)gpu->restSteps, LEAST_STEPS_BETWEEN_RESTS, MOST_STEPS_BETWEEN_RESTS ) );
    gpu->nextRest = gpu->step + gpu->restSteps;
}

static void prepareBuffers( b3World* world );
static bool belongsOnGpu( b3World* world, const b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    int jointCount;
    int contactCount = countAwakeContacts( world, &jointCount );
    // (a recording's replay has to come out the same, on any machine)
    if ( gpu->lost || ( context->dt > 0.0f ) == false || b3GetSolverSet( world, b3_awakeSet )->bodySims.count == 0 ||
         jointCount > 0 || world->recording != NULL || world->preSolveFcn != NULL || world->customFilterFcn != NULL ||
         world->frictionCallback != b3DefaultFrictionCallback ||
         world->restitutionCallback != b3DefaultRestitutionCallback )
    {
        return false;
    }
    if ( gpu->active )
    {
        // (once there it stays until it's well below: coming back costs)
        contactCount += gpu->poolHigh - gpu->poolFree;
        if ( contactCount < gpu->minContacts / 2 && gpu->resetPool == false )
        {
            return false;
        }
        FOR_TOUCHED( world->gpuTouched.shapes, world->shapes.count, id )
        {
            if ( ( world->gpuTouched.shapes[id] & b3_gpuTouchShape ) != 0 )
            {
                noteShape( world, id );
                const b3Shape* shape = world->shapes.data + id;
                if ( shape->id == id && shape->proxyKey != B3_NULL_INDEX && isConvex( shape->type ) == false )
                {
                    // (its body's steps are the CPU's to finish from now on)
                    world->gpuTouched.bodies[shape->bodyId] = 1;
                }
            }
        }
        if ( gpu->kindCounts[KIND_CPU] > 0 )
        {
            return false;
        }
        return true;
    }
    if ( contactCount < gpu->minContacts || gpu->step < gpu->cpuUntil )
    {
        return false;
    }
    memset( gpu->kindCounts, 0, sizeof( gpu->kindCounts ) );
    gpu->kindCounts[KIND_NONE] = gpu->shapeCapacity;
    memset( gpu->shapeKinds, KIND_NONE, (size_t)gpu->shapeCapacity );
    for ( int i = 0; i < world->shapes.count; ++i )
    {
        noteShape( world, i );
    }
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
    if ( gpu == NULL )
    {
        return;
    }
    lap( gpu, "between steps" );
    gpu->step += 1;
    gpu->stepping = false;
    gpu->stats.active = false;
    gpu->motionCount = 0;
    gpu->hitCount = 0;
    world->gpuTouched.eventsDue = false;

    // Sleeping bodies that were touched in the last step.
    const uint32_t* wakes = gpu->wakesOut.mapped;
    for ( int i = 0; i < gpu->wakeCount; ++i )
    {
        int id = (int)wakes[i];
        if ( id < world->bodies.count && world->bodies.data[id].id == id && world->bodies.data[id].setIndex >= b3_firstSleepingSet )
        {
            b3WakeSolverSet( world, world->bodies.data[id].setIndex );
        }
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
        // (the CPU finds its pairs in the trees)
        B3_GPU_SYNC_TREES( world );
        if ( gpu->cpuFindsAll )
        {
            gpu->cpuFindsAll = false;
            findAllOnCpu( world );
        }
        if ( gpu->shapesWoke )
        {
            findWokenOnCpu( world );
        }
        if ( gpu->prepared == false && gpu->lost == false )
        {
            prepareBuffers( world );
        }
        return;
    }
    lap( gpu, "belongs" );
    if ( gpu->kindCounts[KIND_FIXED] > 0 )
    {
        B3_GPU_SYNC_TREES( world );
    }
    bool ok = true;
    if ( gpu->active == false )
    {
        ok = enter( world );
    }
    else if ( gpu->woke )
    {
        ok = handOverContacts( world );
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
    b3Softness dynamicSoft = context->contactSoftness, staticSoft = context->staticSoftness;
    p.h = context->h;
    p.invH = context->inv_h;
    p.contactSpeed = world->contactSpeed;
    p.restitutionThreshold = world->restitutionThreshold;
    p.dynamicBias = dynamicSoft.massScale * dynamicSoft.biasRate;
    p.dynamicMass = dynamicSoft.massScale;
    p.dynamicImpulse = dynamicSoft.impulseScale;
    p.maxLinearSpeed = context->maxLinearVelocity;
    p.staticBias = staticSoft.massScale * staticSoft.biasRate;
    p.staticMass = staticSoft.massScale;
    p.staticImpulse = staticSoft.impulseScale;
    p.maxAngularSpeed = B3_MAX_ROTATION * context->inv_dt;
    p.gravity = world->gravity;
    p.linearSlop = B3_LINEAR_SLOP;
    p.recycleDistance = world->contactRecycleDistance;
    p.hitThreshold = world->hitEventThreshold;
    p.warmStart = world->enableWarmStarting ? 1.0f : 0.0f;
    p.propagateRestitution = world->enableRestitutionPropagation ? 1 : 0;
    p.listStride = (uint32_t)listStride( gpu );
    p.step = gpu->step;
    p.findAll = gpu->findAll ? 1 : 0;
    p.cellSize = gpu->cellSize;
    p.gridMask = gridCells( gpu ) - 1;
    p.pairMask = powerOfTwo( 2 * (uint32_t)gpu->contactCapacity ) - 1;
    p.contactCapacity = (uint32_t)gpu->contactCapacity;
    p.bodyStride = (uint32_t)gpu->bodyCapacity;
    p.colorLimit = (uint32_t)gpu->colorLimit;
    p.regionColorLimit = (uint32_t)gpu->regionColorLimit;
    p.motionSpeed = gpu->slowestMotion > 0.0f ? gpu->motionSpeed : FLT_MAX;
    p.dt = context->dt;
    p.regionCount = (uint32_t)gpu->regionCount;
    p.solveRegions = gpu->useRegions && gpu->regionCount > 0 ? 1 : 0;
    p.rules = ( world->enableSleep ? RULE_SLEEP : 0 ) | ( world->enableContinuous ? RULE_CONTINUOUS : 0 );
    // (what the CPU's contacts carry has no say when they go)
    p.rules |= world->enableSleep && gpu->neverFreeze == false && gpu->lastCpuContacts == 0 ? RULE_FREEZE : 0;
    memcpy( (uint8_t*)gpu->params.mapped + 256 * slot, &p, sizeof( p ) );
}

static bool reserveAll( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    GpuDevice* d = gpu->device;
    uint64_t bodies = (uint64_t)gpu->bodyCapacity, shapes = (uint64_t)gpu->shapeCapacity;
    uint64_t contacts = (uint64_t)gpu->contactCapacity;
    // (buffer, what is in it, its bytes, whether it stays from step to step)
    const struct
    {
        GpuBuffer* buffer;
        GpuBufferKind kind;
        uint64_t size;
        bool keep;
    } all[] = {
        { &gpu->bodies, GPU_LOCAL, bodies * SIZE_BODY, true },
        { &gpu->states, GPU_LOCAL, bodies * SIZE_STATE, true },
        { &gpu->masses, GPU_LOCAL, bodies * SIZE_MASS, true },
        { &gpu->bodyProps, GPU_LOCAL, bodies * sizeof( GpuBodyProps ), true },
        { &gpu->awakeBodies, GPU_LOCAL, bodies * 4, true },
        { &gpu->unpushed, GPU_LOCAL, ( 2 * bodies + REGION_SIZE ) * SIZE_UNPUSHED, false },
        { &gpu->solverStates, GPU_LOCAL, ( 2 * bodies + REGION_SIZE ) * SIZE_STATE, false },
        { &gpu->bodyColors, GPU_LOCAL, bodies * 20 + 4 * REGION_SIZE, false },
        { &gpu->claims, GPU_LOCAL, bodies * 4 * COLOR_COUNT, false },
        { &gpu->shapes, GPU_LOCAL, shapes * sizeof( GpuShape ), true },
        { &gpu->aabbs, GPU_LOCAL, shapes * sizeof( GpuAabb ), true },
        { &gpu->grid, GPU_LOCAL, (uint64_t)b3MaxInt( (int)gridWords( gpu ), (int)stretchWords( gpu->bodyCapacity / REGION_SIZE + 1 ) ) * 4, false },
        { &gpu->gridBoxes, GPU_LOCAL, ( shapes + 4 ) * sizeof( GpuAabb ), false },
        { &gpu->contacts, GPU_LOCAL, contacts * sizeof( GpuContact ), true },
        { &gpu->contactStates, GPU_LOCAL, contacts * SIZE_CONTACT_STATE, true },
        { &gpu->manifolds, GPU_LOCAL, contacts * sizeof( GpuManifold ), true },
        { &gpu->pool, GPU_LOCAL, ( POOL_SLOTS + contacts ) * 4, true },
        { &gpu->pairTable, GPU_LOCAL, (uint64_t)powerOfTwo( 2 * (uint32_t)contacts ) * 12, false },
        { &gpu->colorContacts, GPU_LOCAL, contacts * 4, false },
        { &gpu->lists, GPU_LOCAL, (uint64_t)listStride( gpu ) * LIST_COUNT * 4, false },
        { &gpu->counters, GPU_LOCAL, COUNTER_COUNT * 4, false },
        { &gpu->args, GPU_LOCAL, ARGS_COUNT * 16, false },
        { &gpu->params, GPU_UPLOAD, 512, false },
        { &gpu->poseUpload, GPU_UPLOAD, bodies * sizeof( GpuBodyPose ), false },
        { &gpu->propsUpload, GPU_UPLOAD, bodies * sizeof( GpuBodyProps ), false },
        { &gpu->countersOut, GPU_READBACK, COUNTER_COUNT * 4, false },
        { &gpu->results[0], GPU_READBACK, bodies * sizeof( b3GpuPose ), true },
        { &gpu->results[1], GPU_READBACK, bodies * sizeof( b3GpuPose ), true },
        { &gpu->boxesOut, GPU_READBACK, shapes * sizeof( GpuAabb ), true },
        { &gpu->fastOut, GPU_READBACK, bodies * sizeof( GpuFastBody ), false },
        { &gpu->hitsOut, GPU_READBACK, MOST_HITS * sizeof( GpuHit ), false },
        { &gpu->motionsOut, GPU_READBACK, MOST_MOTIONS * sizeof( GpuMotion ), false },
        { &gpu->wakesOut, GPU_READBACK, MOST_WAKES * 4, false },
    };
    bool ok = true;
    for ( int i = 0; ok && i < (int)( sizeof( all ) / sizeof( all[0] ) ); ++i )
    {
        ok = gpuReserve( d, all[i].buffer, all[i].kind, all[i].size, all[i].keep );
    }
    return ok;
}

// The buffers for all there is, before the GPU gets the world: making them takes longer than a step, and it gets
// the world as things begin to happen.
static void prepareBuffers( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    gpu->prepared = true;
    int shapes = world->shapes.count;
    gpu->contactCapacity = b3MaxInt( gpu->contactCapacity, b3MaxInt( 2 * gpu->minContacts, CONTACTS_PER_BODY * world->bodies.count ) );
    uint64_t seeds = (uint64_t)( 2 * gpu->minContacts );
    if ( reserveAll( world ) == false ||
         gpuReserve( gpu->device, &gpu->collideUpload, GPU_UPLOAD,
                     (uint64_t)shapes * ( sizeof( GpuShape ) + sizeof( GpuAabb ) + HULL_BYTES + 4 ), false ) == false ||
         gpuReserve( gpu->device, &gpu->hullData, GPU_LOCAL, (uint64_t)shapes * HULL_BYTES, false ) == false ||
         gpuReserve( gpu->device, &gpu->seedUpload, GPU_UPLOAD, seeds * sizeof( GpuContact ), false ) == false ||
         gpuReserve( gpu->device, &gpu->seedManifoldUpload, GPU_UPLOAD, seeds * sizeof( GpuManifold ), false ) == false )
    {
        gpu->lost = true;
    }
}

bool b3GpuBeginStep( b3World* world, b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu == NULL || gpu->active == false )
    {
        return false;
    }
    // (the contacts to come need room too: one that finds none makes all shapes look again)
    int count = gpu->poolHigh - gpu->poolFree + gpu->seedCount;
    if ( count > gpu->contactCapacity / 4 * 3 )
    {
        gpu->contactCapacity *= 2;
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
    int items = gpu->dirtyCount + countAwakeContacts( world, &jointCount );
    b3StageParallelFor( world, b3_taskCollide, &packBodiesTask, items, BODY_BLOCK, context );
    lap( gpu, "gather" );
    return true;
}

typedef struct Upload
{
    uint8_t* base;
    uint64_t at;
} Upload;
static uint64_t uploadRoom( Upload* u, uint64_t bytes )
{
    uint64_t at = u->at;
    u->at = ( u->at + bytes + 255 ) & ~(uint64_t)255;
    return at;
}

// (kernel over so many things, of so many bytes each, that came at this place of the buffer)
static void dispatchUpload( GpuDevice* d, GpuKernel kernel, const GpuBuffer* from, uint64_t at, uint32_t count, size_t bytes,
                            uint32_t start )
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
    for ( uint32_t i = 0; i < count; ++i )
    {
        ids[i] = (uint32_t)awakeSet->bodySims.data[i].bodyId;
    }
    world->gpu->awakeChanged = false;
}

// From how many are in each cell of the grid's buffer to where each starts. (enough for 16 million)
static void dispatchSums( GpuDevice* d, uint32_t cells )
{
    uint32_t blocks = cells >> 8, tops = ( blocks + 255 ) >> 8;
    gpuPush( d, cells, 0, cells, 0 );
    gpuDispatch( d, KERNEL_sumCells, blocks );
    gpuBarrier( d );
    gpuPush( d, blocks, cells, cells + blocks, 0 );
    gpuDispatch( d, KERNEL_sumCells, tops );
    gpuBarrier( d );
    gpuPush( d, tops, cells + blocks, cells + blocks + tops, 0 );
    gpuDispatch( d, KERNEL_sumCells, 1 );
    gpuBarrier( d );
}

void b3GpuSubmitCollide( b3World* world, b3StepContext* context )
{
    b3GpuWorld* gpu = world->gpu;
    GpuDevice* d = gpu->device;
    gpu->stats.pack = b3GetMilliseconds( gpu->waitTicks );
    lap( gpu, "pack" );
    uint64_t submitTicks = b3GetTicks();

    // How much changed, to know how much room it takes.
    uint8_t* shapeBytes = world->gpuTouched.shapes;
    int shapeCount = 0, boundsCount = 0;
    FOR_TOUCHED( shapeBytes, world->shapes.count, id )
    {
        shapeCount += ( shapeBytes[id] & b3_gpuTouchShape ) != 0 ? 1 : 0;
        boundsCount += ( shapeBytes[id] & b3_gpuTouchBounds ) != 0 ? 1 : 0;
    }

    const b3DynamicTree* staticTree = world->broadPhase.trees + b3_staticBody;
    uint32_t awakeCount = gpu->awakeChanged ? (uint32_t)b3GetSolverSet( world, b3_awakeSet )->bodySims.count : 0;
    uint64_t fixedRoom = 256 * 8 + (uint64_t)shapeCount * sizeof( GpuShape ) + (uint64_t)boundsCount * sizeof( GpuAabb ) +
                         (uint64_t)awakeCount * 4 + (uint64_t)staticTree->nodeEnd * sizeof( b3TreeNode );
    // (the shapes first: they may add hulls)
    GpuShape* shapes = b3Alloc( (size_t)b3MaxInt( shapeCount, 1 ) * sizeof( GpuShape ) );
    int n = 0;
    FOR_TOUCHED( shapeBytes, world->shapes.count, id )
    {
        if ( ( shapeBytes[id] & b3_gpuTouchShape ) != 0 )
        {
            shapes[n++] = makeShape( world, id, ( shapeBytes[id] & b3_gpuNewShape ) != 0 );
        }
    }
    uint32_t newWords = gpu->hullWordCount - gpu->hullWordsUploaded;
    bool ok = gpuReserve( d, &gpu->collideUpload, GPU_UPLOAD, fixedRoom + (uint64_t)newWords * 4, false ) &&
              gpuReserve( d, &gpu->hullData, GPU_LOCAL, (uint64_t)b3MaxInt( (int)gpu->hullWordCount, 16 ) * 4, true ) &&
              gpuReserve( d, &gpu->staticNodes, GPU_LOCAL, (uint64_t)b3MaxInt( staticTree->nodeEnd, 2 ) * sizeof( b3TreeNode ), false );
    if ( ok == false )
    {
        b3Free( shapes, (size_t)b3MaxInt( shapeCount, 1 ) * sizeof( GpuShape ) );
        giveUp( world );
        return;
    }
    Upload up = { gpu->collideUpload.mapped, 0 };
    uint64_t shapesAt = uploadRoom( &up, (uint64_t)shapeCount * sizeof( GpuShape ) );
    memcpy( up.base + shapesAt, shapes, (size_t)shapeCount * sizeof( GpuShape ) );
    b3Free( shapes, (size_t)b3MaxInt( shapeCount, 1 ) * sizeof( GpuShape ) );

    uint64_t awakeAt = uploadRoom( &up, (uint64_t)awakeCount * 4 );
    listAwake( world, (uint32_t*)( up.base + awakeAt ), awakeCount );

    uint64_t boundsAt = uploadRoom( &up, (uint64_t)boundsCount * sizeof( GpuAabb ) );
    bool staticChanged = false;
    bool staticAdded = false;
    uint32_t sizes[256] = { 0 };
    GpuAabb* boxesOut = gpu->boxesOut.mapped;
    n = 0;
    FOR_TOUCHED( shapeBytes, world->shapes.count, id )
    {
        if ( ( shapeBytes[id] & b3_gpuTouchBounds ) != 0 )
        {
            const b3Shape* shape = world->shapes.data + id;
            bool there = shape->id == id && shape->proxyKey != B3_NULL_INDEX;
            bool isStatic = there && B3_PROXY_TYPE( shape->proxyKey ) == b3_staticBody;
            staticChanged = staticChanged || isStatic || gpu->shapeStatic[id] != 0;
            staticAdded = staticAdded || isStatic;
            gpu->shapeStatic[id] = isStatic ? 1 : 0;
            GpuAabb aabb = {
                .lower = { FLT_MAX, FLT_MAX, FLT_MAX }, .id = (uint32_t)id, .upper = { -FLT_MAX, -FLT_MAX, -FLT_MAX }, .moved = gpu->step };
            if ( there )
            {
                aabb.lower = world->fatAABBs.data[id].lowerBound;
                aabb.upper = world->fatAABBs.data[id].upperBound;
            }
            if ( gpu->shapeKinds[id] == KIND_CONVEX && isStatic == false )
            {
                sizes[bucketOf( world->fatAABBs.data + id )] += 1;
            }
            memcpy( up.base + boundsAt + (uint64_t)n * sizeof( aabb ), &aabb, sizeof( aabb ) );
            boxesOut[id] = aabb;
            n += 1;
        }
        shapeBytes[id] = 0;
    }
    // (from then on by the last step's counts)
    if ( gpu->cellSize == 0.0f )
    {
        gpu->cellSize = findCellSize( sizes );
    }
    gpu->shapesWoke = false;
    // (one that is gone touches nothing new: while a city comes down that is in every step)
    gpu->findAll = gpu->findAll || staticAdded;

    uint64_t hullsAt = uploadRoom( &up, (uint64_t)newWords * 4 );
    memcpy( up.base + hullsAt, gpu->hullWords + gpu->hullWordsUploaded, (size_t)newWords * 4 );
    uint32_t nodeWords = staticChanged ? (uint32_t)staticTree->nodeEnd * 8 : 0;
    uint64_t nodesAt = uploadRoom( &up, (uint64_t)nodeWords * 4 );
    memcpy( up.base + nodesAt, staticTree->nodes, (size_t)nodeWords * 4 );

    GpuParams params = { 0 };
    writeParams( world, context, 0, params );

    float paceMs = gpu->paceMs > 0.0f ? gpu->paceMs - b3GetMilliseconds( gpu->paceTicks ) : 0.0f;
    gpuPace( d, paceMs );
    gpu->paced = paceMs > 0.0f || gpuIsShared( d );
    gpuBegin( d );
    bindWorld( gpu, 0 );
    gpuDispatch( d, KERNEL_clearCounters, COUNTER_COUNT / 64 );
    gpuBindStorage( d, 14, &gpu->hullData );
    dispatchUpload( d, KERNEL_uploadWords, &gpu->collideUpload, hullsAt, newWords, 4, gpu->hullWordsUploaded );
    gpu->hullWordsUploaded = gpu->hullWordCount;
    gpuBindStorage( d, 14, &gpu->staticNodes );
    dispatchUpload( d, KERNEL_uploadWords, &gpu->collideUpload, nodesAt, nodeWords, 4, 0 );
    gpuBindStorage( d, 14, &gpu->awakeBodies );
    dispatchUpload( d, KERNEL_uploadWords, &gpu->collideUpload, awakeAt, awakeCount, 4, 0 );
    dispatchUpload( d, KERNEL_uploadBodyProps, &gpu->propsUpload, 0, (uint32_t)b3AtomicLoadInt( &gpu->propsCount ), sizeof( GpuBodyProps ), 0 );
    dispatchUpload( d, KERNEL_uploadShapes, &gpu->collideUpload, shapesAt, (uint32_t)shapeCount, sizeof( GpuShape ), 0 );
    dispatchUpload( d, KERNEL_uploadAabbs, &gpu->collideUpload, boundsAt, (uint32_t)boundsCount, sizeof( GpuAabb ), 0 );
    if ( gpu->resetPool )
    {
        gpuDispatch( d, KERNEL_resetPool, 1 );
        gpu->resetPool = false;
    }
    clearBuffer( d, &gpu->pairTable, powerOfTwo( 2 * (uint32_t)gpu->contactCapacity ) );
    clearBuffer( d, &gpu->grid, gridWords( gpu ) );
    gpuBarrier( d );
    dispatchUpload( d, KERNEL_uploadBodyPoses, &gpu->poseUpload, 0, (uint32_t)b3AtomicLoadInt( &gpu->poseCount ), sizeof( GpuBodyPose ), 0 );
    if ( newWords > 0 )
    {
        gpuBarrierToInput( d, &gpu->hullData );
    }
    if ( nodeWords > 0 )
    {
        gpuBarrierToInput( d, &gpu->staticNodes );
    }
    gpuBarrier( d );
    gpuMark( d, "upload" );
    gpuCut( d );

    uint32_t allShapes = (uint32_t)world->shapes.count;
    gpuBindStorage( d, 13, &gpu->args );
    gpuPush( d, (uint32_t)gpu->poolHigh, 0, shapeCount > 0 ? 1 : 0, 0 );
    gpuDispatch( d, KERNEL_keepContacts, groupsOf( (uint32_t)gpu->poolHigh ) );
    gpuPush( d, allShapes, 0, 0, 0 );
    gpuDispatch( d, KERNEL_insertShapes, groupsOf( allShapes ) );
    gpuBarrier( d );
    if ( gpu->seedCount > 0 )
    {
        gpuWrote( d, &gpu->seedManifoldUpload, 0, (uint64_t)gpu->seedManifoldCount * sizeof( GpuManifold ) );
        gpuBindInput( d, 2, &gpu->seedManifoldUpload, 0 );
        dispatchUpload( d, KERNEL_seedContacts, &gpu->seedUpload, 0, (uint32_t)gpu->seedCount, sizeof( GpuContact ), 0 );
        gpu->seedCount = 0;
        gpu->seedManifoldCount = 0;
    }
    gpuDispatch( d, KERNEL_writeFindArgs, 1 );
    dispatchSums( d, gridCells( gpu ) );
    gpuPush( d, allShapes, 0, 0, 0 );
    gpuBindStorage( d, 15, &gpu->gridBoxes );
    gpuDispatch( d, KERNEL_placeShapes, groupsOf( allShapes ) );
    gpuBarrierToArgs( d, &gpu->args );
    gpuMark( d, "keep contacts" );
    gpuCut( d );
    gpuPush( d, allShapes, 0, 0, 0 );
    gpuDispatchIndirect( d, KERNEL_findPairs, &gpu->args, 16 * LIST_MOVED );
    gpuDispatch( d, KERNEL_findLargePairs, groupsOf( allShapes ) );
    if ( staticTree->proxyCount > 0 )
    {
        gpuBindInput( d, 1, &gpu->staticNodes, 0 );
        gpuDispatchIndirect( d, KERNEL_findStaticPairs, &gpu->args, 16 * LIST_MOVED );
    }
    gpuBarrier( d );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_settlePool, 1 );
    gpuBarrierToArgs( d, &gpu->args );
    gpuMark( d, "find pairs" );
    gpuCut( d );

    uint32_t allBodies = (uint32_t)world->bodies.count;
    gpuPush( d, allBodies, 0, 0, 0 );
    gpuDispatch( d, KERNEL_noteSpeeds, groupsOf( allBodies ) );
    gpuBarrier( d );
    gpuDispatchIndirect( d, KERNEL_spreadUnrest, &gpu->args, 16 * ARGS_POOL );
    gpuBarrier( d );
    gpuDispatchIndirect( d, KERNEL_spreadFurther, &gpu->args, 16 * ARGS_POOL );
    gpuBarrier( d );
    gpuDispatch( d, KERNEL_freezeBodies, groupsOf( allBodies ) );
    gpuBarrier( d );
    gpuMark( d, "freeze" );

    gpuBindInput( d, 0, &gpu->hullData, 0 );
    gpuDispatchIndirect( d, KERNEL_cullContacts, &gpu->args, 16 * ARGS_POOL );
    gpuBarrier( d );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeNarrowPhaseArgs, 1 );
    gpuBarrierToArgs( d, &gpu->args );
    gpuMark( d, "cull" );
    gpuDispatchIndirect( d, KERNEL_collideRound, &gpu->args, 16 * LIST_ROUND );
    gpuDispatchIndirect( d, KERNEL_collideHullAndRound, &gpu->args, 16 * LIST_HULL_ROUND );
    gpuDispatchIndirect( d, KERNEL_collideHullPairs, &gpu->args, 16 * LIST_HULLS );
    gpuDispatchIndirect( d, KERNEL_collideLargeHullPairs, &gpu->args, 16 * LIST_LARGE_HULLS );
    gpuBarrier( d );
    gpuMark( d, "narrow phase" );
    gpuSubmit( d );
    gpu->findAll = false;
    gpu->stats.submit = b3GetMilliseconds( submitTicks );
    lap( gpu, "record collide" );
}

static void ( *s_waitCallback )( bool begin );

void b3SetGpuWaitCallback( void ( *callback )( bool begin ) )
{
    s_waitCallback = callback;
}

static void waitForSolveTask( void* taskContext )
{
    b3GpuWorld* gpu = taskContext;
    if ( s_waitCallback != NULL )
    {
        s_waitCallback( true );
    }
    uint64_t ticks = b3GetTicks();
    if ( ( gpu->paced ? gpuWaitPaced( gpu->device ) : gpuWait( gpu->device ) ) == false )
    {
        gpu->lost = true;
    }
    gpu->stats.wait = b3GetMilliseconds( ticks );
    if ( s_waitCallback != NULL )
    {
        s_waitCallback( false );
    }
}

static void nothingTask( void* taskContext )
{
    (void)taskContext;
}

static void dispatchColors( b3GpuWorld* gpu, GpuKernel kernel, GpuKernel overflowKernel, const ColorRange* cpuColors )
{
    GpuDevice* d = gpu->device;
    // (as many groups as the last step needed and some more, and each goes on while there are contacts: contact_solver.slang)
    bool direct = gpuChecksArgs( d );
    if ( direct )
    {
        gpuDispatch( d, overflowKernel, 1 );
    }
    else
    {
        gpuDispatchIndirect( d, overflowKernel, &gpu->args, 16 * ( ARGS_COLORS + OVERFLOW_COLOR ) );
    }
    gpuBarrier( d );
    for ( int i = 0; i < gpu->colorLimit; ++i )
    {
        if ( direct )
        {
            uint32_t groups = groupsOf( (uint32_t)gpu->betweenSizes[i] * 9 / 8 ) + 1;
            gpuPush( d, 64 * groups, 0, (uint32_t)i, 0 );
            gpuDispatch( d, kernel, groups );
        }
        else
        {
            gpuPush( d, 0, 0, (uint32_t)i, 0 );
            gpuDispatchIndirect( d, kernel, &gpu->args, 16 * (uint64_t)( ARGS_COLORS + i ) );
        }
        if ( cpuColors[i].count > 0 )
        {
            gpuPush( d, cpuColors[i].count, cpuColors[i].start, 0, 1 );
            gpuDispatch( d, kernel, groupsOf( cpuColors[i].count ) );
        }
        gpuBarrier( d );
    }
}

// Whether the regions are to be made again, of so many bodies (see sort_regions.slang).
static bool planRegions( b3GpuWorld* gpu, int awakeBodyCount )
{
    if ( gpu->useRegions == false || gpu->cellSize <= 0.0f )
    {
        gpu->regionCount = 0;
        return false;
    }
    if ( gpu->step < gpu->nextSort && gpu->sortedInto == gpu->bodyColors.resource && gpu->sortCapacity == gpu->bodyCapacity )
    {
        return false;
    }
    gpu->sortedInto = gpu->bodyColors.resource;
    gpu->sortCapacity = gpu->bodyCapacity;
    gpu->nextSort = gpu->step + STEPS_BETWEEN_SORTS;
    gpu->regionCount = ( awakeBodyCount + REGION_SIZE - 1 ) / REGION_SIZE;
    return true;
}

static void sortRegions( b3GpuWorld* gpu, uint32_t bodyCount )
{
    GpuDevice* d = gpu->device;
    gpuBindStorage( d, 13, &gpu->awakeBodies );
    gpuPush( d, bodyCount, 0, 0, 0 );
    gpuDispatch( d, KERNEL_makeRegionKeys, groupsOf( bodyCount ) );
    gpuPush( d, (uint32_t)gpu->bodyCapacity, 0, 0, 0 );
    gpuDispatch( d, KERNEL_forgetPlaces, groupsOf( (uint32_t)gpu->bodyCapacity ) );
    gpuBarrier( d );
    for ( uint32_t pass = 0; pass < 8; ++pass )
    {
        gpuPush( d, bodyCount, 4 * pass, groupsOf( bodyCount ), pass & 1 );
        gpuDispatch( d, KERNEL_countDigits, groupsOf( bodyCount ) );
        gpuBarrier( d );
        dispatchSums( d, digitCells( (int)bodyCount ) );
        gpuPush( d, bodyCount, 4 * pass, groupsOf( bodyCount ), pass & 1 );
        gpuDispatch( d, KERNEL_moveByDigit, groupsOf( bodyCount ) );
        gpuBarrier( d );
    }
    gpuPush( d, bodyCount, 0, 0, 0 );
    gpuDispatch( d, KERNEL_takePlaces, 2 * (uint32_t)gpu->regionCount );
    gpuBarrier( d );
    gpuMark( d, "sort regions" );
}

static void dispatchRegions( b3GpuWorld* gpu, GpuKernel kernel )
{
    if ( gpu->useRegions && gpu->regionCount > 0 )
    {
        gpuDispatch( gpu->device, kernel, (uint32_t)gpu->regionCount );
    }
}

static void packCpuContact( b3World* world, b3StepContext* context, int id, uint32_t color, uint32_t* manifoldAt, GpuCpuContact* out,
                            GpuManifold* manifoldsOut )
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
    {
        packManifold( manifoldsOut + *manifoldAt + i, contact->manifolds + i );
    }
    *manifoldAt += (uint32_t)contact->manifoldCount;
    world->gpu->restitution = world->gpu->restitution || c.restitution > 0.0f;
}

// (b3BeginSolve's work, without the CPU solver's: they go together)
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
    context->hitVelocities =
        b3StackAlloc( &world->stack, awakeBodyCount * (int)sizeof( b3BodyVelocity ), "hit velocities" );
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
        b3TaskContext* taskContext = b3Array_Get( world->taskContexts, i );
        b3SetBitCountAndClear( &taskContext->jointStateBitSet, jointIdCapacity );
        b3SetBitCountAndClear( &taskContext->hitEventBitSet, contactIdCapacity );
        taskContext->hasHitEvents = false;
    }
    gpu->solvedCpuContacts = 0;
    if ( gpu->lost )
    {
        // (it gave up since the step began: nothing moves in this one)
        b3AddTask( context, b3_taskSolver, &waitForSolveTask, gpu );
        return true;
    }

    // Room for the CPU's contacts. (Convex ones are there when bodies woke up since the step began.)
    int cpuTotal = 0, cpuManifoldTotal = 0;
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        const b3GraphColor* color = world->constraintGraph.colors + i;
        cpuTotal += color->convexContacts.count + color->contacts.count;
        cpuManifoldTotal += color->convexContacts.count;
        for ( int j = 0; j < color->contacts.count; ++j )
        {
            cpuManifoldTotal += color->contacts.data[j].manifoldCount;
        }
    }
    // Bodies that woke up as the CPU's contacts began.
    gatherDirty( world, true );
    int lateBodies = gpu->dirtyCount;
    uint32_t lateAwakeCount = gpu->awakeChanged ? (uint32_t)awakeBodyCount : 0;
    if ( gpu->cpuContactCapacity < cpuTotal )
    {
        int capacity = growCapacity( gpu->cpuContactCapacity, cpuTotal );
        gpu->cpuContactIds = growArray( gpu->cpuContactIds, gpu->cpuContactCapacity, capacity, sizeof( int ), 0 );
        gpu->cpuContactCapacity = capacity;
    }
    uint64_t room = 256 * 5 + (uint64_t)cpuTotal * sizeof( GpuCpuContact ) + (uint64_t)cpuManifoldTotal * sizeof( GpuManifold ) +
                    (uint64_t)lateBodies * ( sizeof( GpuBodyPose ) + sizeof( GpuBodyProps ) ) + 256 + (uint64_t)lateAwakeCount * 4;
    bool ok = gpuReserve( d, &gpu->solveUpload, GPU_UPLOAD, room, false );
    uint64_t constraintCount = (uint64_t)( gpu->contactCapacity + cpuManifoldTotal );
    ok = ok && gpuReserve( d, &gpu->constraints, GPU_LOCAL, constraintCount * SIZE_CONSTRAINT, false );
    ok = ok && gpuReserve( d, &gpu->frictionConstraints, GPU_LOCAL, constraintCount * SIZE_FRICTION_CONSTRAINT, false );
    ok = ok && gpuReserve( d, &gpu->impulses, GPU_LOCAL, constraintCount * SIZE_IMPULSES, false );
    ok = ok && gpuReserve( d, &gpu->impulsesOut, GPU_READBACK, (uint64_t)b3MaxInt( cpuManifoldTotal, 1 ) * sizeof( GpuCpuImpulse ), false );
    if ( ok == false )
    {
        gpu->lost = true;
        b3AddTask( context, b3_taskSolver, &waitForSolveTask, gpu );
        return true;
    }

    Upload up = { gpu->solveUpload.mapped, 0 };
    uint64_t cpuContactsAt = uploadRoom( &up, (uint64_t)cpuTotal * sizeof( GpuCpuContact ) );
    uint64_t cpuManifoldsAt = uploadRoom( &up, (uint64_t)cpuManifoldTotal * sizeof( GpuManifold ) );
    uint64_t latePosesAt = uploadRoom( &up, (uint64_t)lateBodies * sizeof( GpuBodyPose ) );
    uint64_t latePropsAt = uploadRoom( &up, (uint64_t)lateBodies * sizeof( GpuBodyProps ) );
    uint64_t lateAwakeAt = uploadRoom( &up, (uint64_t)lateAwakeCount * 4 );
    GpuCpuContact* cpuContacts = (GpuCpuContact*)( up.base + cpuContactsAt );
    GpuManifold* cpuManifolds = (GpuManifold*)( up.base + cpuManifoldsAt );

    ColorRange cpuColors[COLOR_COUNT] = { 0 };
    uint32_t cpuCount = 0, cpuManifoldCount = 0;
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        const b3GraphColor* color = world->constraintGraph.colors + i;
        uint32_t gpuColor = i == B3_OVERFLOW_INDEX ? OVERFLOW_COLOR : (uint32_t)i;
        ColorRange range = { cpuCount, 0 };
        for ( int j = 0; j < color->convexContacts.count + color->contacts.count; ++j )
        {
            int id = j < color->convexContacts.count ? color->convexContacts.data[j]
                                                     : color->contacts.data[j - color->convexContacts.count].contactId;
            packCpuContact( world, context, id, gpuColor, &cpuManifoldCount, cpuContacts + cpuCount, cpuManifolds );
            gpu->cpuContactIds[cpuCount++] = id;
        }
        range.count = cpuCount - range.start;
        cpuColors[gpuColor] = range;
        if ( range.count > 0 && gpuColor != OVERFLOW_COLOR )
        {
            gpu->colorLimit = b3MaxInt( gpu->colorLimit, i + 1 );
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
    listAwake( world, (uint32_t*)( up.base + lateAwakeAt ), lateAwakeCount );

    lap( gpu, "set up solve" );
    bool sort = planRegions( gpu, awakeBodyCount );
    GpuParams params = {
        .cpuContactCount = cpuCount,
        .cpuManifoldCount = cpuManifoldCount,
        .cpuOverflowStart = cpuColors[OVERFLOW_COLOR].start,
        .cpuOverflowCount = cpuColors[OVERFLOW_COLOR].count,
    };
    writeParams( world, context, 1, params );

    uint32_t allBodies = (uint32_t)world->bodies.count;
    gpuBegin( d );
    bindWorld( gpu, 1 );
    if ( lateBodies > 0 )
    {
        gpuBindStorage( d, 14, &gpu->awakeBodies );
        dispatchUpload( d, KERNEL_uploadWords, &gpu->solveUpload, lateAwakeAt, lateAwakeCount, 4, 0 );
        dispatchUpload( d, KERNEL_uploadBodyProps, &gpu->solveUpload, latePropsAt, (uint32_t)lateBodies, sizeof( GpuBodyProps ), 0 );
        gpuBarrier( d );
        dispatchUpload( d, KERNEL_uploadBodyPoses, &gpu->solveUpload, latePosesAt, (uint32_t)lateBodies, sizeof( GpuBodyPose ), 0 );
    }
    if ( sort )
    {
        gpuBarrier( d );
        sortRegions( gpu, (uint32_t)awakeBodyCount );
    }
    clearBuffer( d, &gpu->bodyColors, 2 * (uint32_t)gpu->bodyCapacity + allBodies );
    clearBuffer( d, &gpu->claims, COLOR_COUNT * allBodies );
    clearBuffer( d, &gpu->grid, stretchWords( gpu->regionCount ) );
    clearBuffer( d, &gpu->unpushed, SIZE_UNPUSHED / 4 * ( (uint32_t)gpu->regionCount * REGION_SIZE + allBodies ) );
    gpuBarrier( d );

    gpuWrote( d, &gpu->solveUpload, cpuContactsAt, (uint64_t)cpuCount * sizeof( GpuCpuContact ) );
    gpuWrote( d, &gpu->solveUpload, cpuManifoldsAt, (uint64_t)cpuManifoldCount * sizeof( GpuManifold ) );
    gpuBindInput( d, 3, &gpu->solveUpload, cpuContactsAt );
    gpuBindInput( d, 4, &gpu->solveUpload, cpuManifoldsAt );
    gpuBindStorage( d, 13, &gpu->args );
    gpuBindStorage( d, 14, &gpu->wakesOut );
    if ( cpuCount > 0 )
    {
        gpuPush( d, cpuCount, 0, 0, 0 );
        gpuDispatch( d, KERNEL_markCpuColors, groupsOf( cpuCount ) );
        gpuBarrier( d );
    }
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeTouchingArgs, 1 );
    gpuBarrierToArgs( d, &gpu->args );
    gpuDispatchIndirect( d, KERNEL_keepColors, &gpu->args, 16 * ARGS_TOUCHING );
    gpuBarrier( d );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeColorArgs, 1 );
    gpuBarrierToArgs( d, &gpu->args );
    for ( int round = 0; round < gpu->colorRounds; ++round )
    {
        gpuPush( d, 0, (uint32_t)round, 0, 0 );
        gpuDispatchIndirect( d, KERNEL_proposeColors, &gpu->args, 16 * LIST_UNCOLORED );
        gpuBarrier( d );
        gpuDispatchIndirect( d, KERNEL_claimColors, &gpu->args, 16 * LIST_UNCOLORED );
        gpuBarrier( d );
    }
    gpuDispatchIndirect( d, KERNEL_overflowColors, &gpu->args, 16 * LIST_UNCOLORED );
    gpuBarrier( d );
    gpuDispatchIndirect( d, KERNEL_countStretches, &gpu->args, 16 * ARGS_TOUCHING );
    gpuBarrier( d );
    dispatchSums( d, stretchCells( gpu->regionCount ) );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeColorRanges, 1 );
    gpuBarrierToArgs( d, &gpu->args );
    gpuDispatchIndirect( d, KERNEL_sortByColor, &gpu->args, 16 * ARGS_TOUCHING );
    gpuBarrier( d );
    gpuMark( d, "color" );
    gpuCut( d );

    gpuBindStorage( d, 13, &gpu->awakeBodies );
    gpuBindStorage( d, 20, &gpu->solverStates );
    gpuPush( d, allBodies, 0, 0, 0 );
    gpuDispatch( d, KERNEL_takeBodies, groupsOf( allBodies ) );
    gpuBarrier( d );
    gpuDispatchIndirect( d, KERNEL_prepareContacts, &gpu->args, 16 * ARGS_SOLVED );
    gpuPush( d, cpuCount, 0, 0, 0 );
    gpuDispatch( d, KERNEL_prepareCpuContacts, groupsOf( cpuCount ) );
    gpuBarrier( d );
    gpuMark( d, "prepare" );
    gpuCut( d );

    uint32_t bodyCount = (uint32_t)awakeBodyCount;
    for ( int step = 0; step < context->subStepCount; ++step )
    {
        gpuPush( d, bodyCount, (uint32_t)step, 0, 0 );
        gpuDispatch( d, KERNEL_integrateVelocities, groupsOf( bodyCount ) );
        gpuBarrier( d );
        gpuMark( d, "integrate" );
        dispatchColors( gpu, KERNEL_pushContacts, KERNEL_pushOverflow, cpuColors );
        gpuMark( d, "push" );
        // (the bodies of a region by itself: with its contacts)
        gpuPush( d, bodyCount, 0, 0, 0 );
        gpuDispatch( d, KERNEL_integratePositions, groupsOf( bodyCount ) );
        dispatchRegions( gpu, KERNEL_solveRegions );
        gpuBarrier( d );
        gpuMark( d, "regions" );
        dispatchColors( gpu, KERNEL_relaxContacts, KERNEL_relaxOverflow, cpuColors );
        gpuMark( d, "relax" );
        gpuCut( d );
    }
    for ( int i = 0; gpu->restitution && i < world->restitutionIterations; ++i )
    {
        dispatchColors( gpu, KERNEL_restituteContacts, KERNEL_restituteOverflow, cpuColors );
        dispatchRegions( gpu, KERNEL_restituteRegions );
        gpuBarrier( d );
    }

    gpuMark( d, "restitution" );

    gpuBindStorage( d, 14, &gpu->motionsOut );
    gpuBindStorage( d, 15, &gpu->hitsOut );
    gpuDispatchIndirect( d, KERNEL_storeImpulses, &gpu->args, 16 * ARGS_SOLVED );
    gpuBindStorage( d, 14, &gpu->impulsesOut );
    gpuPush( d, cpuManifoldCount, 0, 0, 0 );
    gpuDispatch( d, KERNEL_storeCpuImpulses, groupsOf( cpuManifoldCount ) );
    gpuBarrier( d );
    gpuMark( d, "store" );

    uint32_t allShapes = (uint32_t)world->shapes.count;
    gpuBindStorage( d, 14, &gpu->results[1 - gpu->current] );
    gpuBindStorage( d, 15, &gpu->fastOut );
    gpuPush( d, bodyCount, 0, 0, 0 );
    gpuDispatch( d, KERNEL_startWays, groupsOf( bodyCount ) );
    gpuDispatch( d, KERNEL_finishBodies, groupsOf( bodyCount ) );
    gpuBarrier( d );
    gpuBindStorage( d, 14, &gpu->boxesOut );
    gpuPush( d, allShapes, 0, 0, 0 );
    gpuDispatch( d, KERNEL_finishShapes, groupsOf( allShapes ) );
    gpuBarrier( d );
    gpuMark( d, "finish" );
    gpuCut( d );

    // Those that moved so far that they may have passed through something.
    gpuBindStorage( d, 13, &gpu->args );
    gpuBarrierFromArgs( d, &gpu->args );
    gpuDispatch( d, KERNEL_writeSweepArgs, 1 );
    gpuBarrierToArgs( d, &gpu->args );
    gpuBindStorage( d, 13, &gpu->awakeBodies );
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
    gpuBindStorage( d, 14, &gpu->boxesOut );
    gpuDispatchIndirect( d, KERNEL_finishFastShapes, &gpu->args, 16 * ARGS_FAST_SHAPES );
    gpuBarrier( d );
    gpuMark( d, "sweep" );
    gpuCut( d );
    // (who could sleep, for the next step: b3GpuPlanStep asks)
    if ( mayRest( world, gpu->step + 1 ) )
    {
        gpuPush( d, bodyCount, 0, 0, 0 );
        gpuDispatch( d, KERNEL_startIslands, groupsOf( bodyCount ) );
        gpuBarrier( d );
        gpuDispatchIndirect( d, KERNEL_joinIslands, &gpu->args, 16 * ARGS_POOL );
        gpuBarrier( d );
        gpuDispatch( d, KERNEL_markRestless, groupsOf( bodyCount ) );
        gpuBarrier( d );
        gpuDispatch( d, KERNEL_countRestful, groupsOf( bodyCount ) );
        gpuBarrier( d );
    }
    gpuBindStorage( d, 14, &gpu->countersOut );
    gpuDispatch( d, KERNEL_storeCounters, COUNTER_COUNT / 64 );
    gpuMark( d, "islands" );
    gpuFetch( d, &gpu->countersOut, COUNTER_COUNT * 4 );
    gpuFetchStamped( d, &gpu->results[1 - gpu->current], (uint64_t)allBodies * sizeof( b3GpuPose ), sizeof( b3GpuPose ),
                     offsetof( b3GpuPose, step ), gpu->step );
    gpuFetchStamped( d, &gpu->boxesOut, (uint64_t)allShapes * sizeof( GpuAabb ), sizeof( GpuAabb ), offsetof( GpuAabb, moved ),
                     gpu->step + 1 );
    gpuFetch( d, &gpu->fastOut, (uint64_t)b3MinInt( awakeBodyCount, FAST_FETCHED ) * sizeof( GpuFastBody ) );
    gpuFetch( d, &gpu->hitsOut, MOST_HITS * sizeof( GpuHit ) );
    gpuFetch( d, &gpu->motionsOut, MOST_MOTIONS * sizeof( GpuMotion ) );
    gpuFetch( d, &gpu->wakesOut, MOST_WAKES * 4 );
    gpuFetch( d, &gpu->impulsesOut, (uint64_t)cpuManifoldCount * sizeof( GpuCpuImpulse ) );
    gpuSubmit( d );

    world->profile.solverSetup = b3GetMilliseconds( setupTicks );
    lap( gpu, "record solve" );
    context->constraintTicks = b3GetTicks();
    if ( gpu->paced )
    {
        waitForSolveTask( gpu );  // (this thread: a worker would be missed for so long)
        b3AddTask( context, b3_taskSolver, &nothingTask, gpu );  // (a stage has one at least)
    }
    else
    {
        b3AddTask( context, b3_taskSolver, &waitForSolveTask, gpu );
    }
    return true;
}

// (before the last step. None for bodies that weren't awake)
static b3BodyVelocity velocityBefore( const b3GpuWorld* gpu, int bodyId )
{
    const b3GpuPose* before = (const b3GpuPose*)gpu->results[1 - gpu->current].mapped + bodyId;
    return before->step == gpu->resultStep - 1 ? ( b3BodyVelocity ){ before->v, before->w } : ( b3BodyVelocity ){ 0 };
}

// The impulses of the contacts the CPU found, for their next warm start.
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
            // (b3BeginBullets makes the events)
            for ( int side = 0; side < 2; ++side )
            {
                const b3Body* body = world->bodies.data + contact->edges[side].bodyId;
                if ( body->setIndex == b3_awakeSet )
                {
                    context->hitVelocities[body->localIndex] = velocityBefore( gpu, contact->edges[side].bodyId );
                }
            }
            b3SetBit( &taskContext->hitEventBitSet, (uint32_t)contact->contactId );
            taskContext->hasHitEvents = true;
        }
    }
}

// What each pass took, on average over a second's steps.
static void printPassTimes( b3GpuWorld* gpu, int between, int colors, int regionColors )
{
    static struct { const char* name; float ms; } sums[32];
    static int count, steps;
    const b3GpuStats* s = &gpu->stats;
    for ( int i = 0; i < s->markCount; ++i )
    {
        int k = 0;
        while ( k < count && strcmp( sums[k].name, s->markNames[i] ) != 0 )
        {
            k += 1;
        }
        if ( k == count )
        {
            sums[count++].name = s->markNames[i];
        }
        sums[k].ms += s->markMs[i];
    }
    if ( ++steps < 60 )
    {
        return;
    }
    float total = 0.0f;
    for ( int k = 0; k < count; ++k )
    {
        total += sums[k].ms;
    }
    printf( "gpu step: %.2f ms, %d resting and %d frozen bodies, %d contacts, %d solved, %d between %d regions, %d colors, %d within, + %d:", total / steps, gpu->restingCount, s->frozen, s->gpuContacts, s->solved,
            between, gpu->regionCount, colors, regionColors, s->overflow );
    for ( int k = 0; k < count; ++k )
    {
        printf( " %s %.2f", sums[k].name, sums[k].ms / steps );
        sums[k].ms = 0.0f;
    }
    const uint32_t* counters = gpu->countersOut.mapped;
    printf( "\n  by color" );
    for ( int i = 0; i < COLOR_COUNT; ++i )
    {
        printf( " %d/%d", (int)( counters[COUNTER_COLOR_SIZE + i] - counters[COUNTER_BETWEEN_SIZE + i] ), (int)counters[COUNTER_BETWEEN_SIZE + i] );
    }
    printf( " (within/between regions)\n  cpu" );
    for ( int i = 0; i < gpu->lapCount; ++i )
    {
        printf( " %s %.2f,", gpu->laps[i].name, gpu->laps[i].ms / steps );
        gpu->laps[i].ms = 0.0f;
    }
    printf( " (fast bodies: %d, stopped %d, for the CPU %d)\n", s->fast, s->swept, s->finished );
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
    if ( gpu->lost )
    {
        giveUp( world );
        return;
    }
    gpu->current = 1 - gpu->current;
    gpu->resultStep = gpu->step;
    // (all: b3GpuSyncBody sees who isn't awake)
    for ( int i = 0; i < world->bodies.count; ++i )
    {
        world->gpuTouched.stale[i].value = 1;
    }
    b3AtomicStoreInt( &world->gpuTouched.treesStale, 1 );
    readCpuImpulses( world, context );

    const uint32_t* counters = gpu->countersOut.mapped;
    gpu->hitCount = b3MinInt( (int)counters[COUNTER_HITS], MOST_HITS );
    gpu->fastCount = (int)counters[COUNTER_FAST];
    if ( gpu->fastCount > FAST_FETCHED && gpuFetchNow( gpu->device, &gpu->fastOut, (uint64_t)gpu->fastCount * sizeof( GpuFastBody ) ) == false )
    {
        gpu->fastCount = FAST_FETCHED;
        gpu->lost = true;
    }
    gpu->restingCount = (int)counters[COUNTER_RESTING];
    gpu->movingCount = (int)counters[COUNTER_MOVING];
    gpu->restfulCount = (int)counters[COUNTER_RESTFUL];
    gpu->cellSize = findCellSize( counters + COUNTER_SIZES );
    gpu->motionCount = b3MinInt( (int)counters[COUNTER_MOTIONS], MOST_MOTIONS );
    gpu->wakeCount = b3MinInt( (int)counters[COUNTER_WAKES], MOST_WAKES );
    gpu->poolHigh = (int)counters[COUNTER_POOL_HIGH];
    gpu->poolFree = (int)counters[COUNTER_POOL_FREE];
    if ( counters[COUNTER_DROPPED] > 0 )
    {
        gpu->contactCapacity = b3MaxInt( 2 * gpu->contactCapacity, gpu->contactCapacity + 2 * (int)counters[COUNTER_DROPPED] );
        gpu->findAll = true;
    }

    // (only so many colors are dispatched: a few more than there were)
    int colorCount = 0, regionColorCount = 0;
    for ( int i = 0; i < COLOR_COUNT; ++i )
    {
        gpu->colorSizes[i] = (int)counters[COUNTER_COLOR_SIZE + i];
        gpu->betweenSizes[i] = (int)counters[COUNTER_BETWEEN_SIZE + i];
    }
    for ( int i = 0; i < OVERFLOW_COLOR; ++i )
    {
        uint32_t between = counters[COUNTER_BETWEEN_SIZE + i];
        colorCount = between > 0 ? i + 1 : colorCount;
        regionColorCount = counters[COUNTER_COLOR_SIZE + i] > between ? i + 1 : regionColorCount;
    }
    int overflow = (int)counters[COUNTER_COLOR_SIZE + OVERFLOW_COLOR];
    gpu->colorLimit = overflow > 0 ? OVERFLOW_COLOR : b3MinInt( colorCount + 3, OVERFLOW_COLOR );
    gpu->regionColorLimit = overflow > 0 ? OVERFLOW_COLOR : b3MinInt( regionColorCount + 3, OVERFLOW_COLOR );
    gpu->colorRounds = overflow > 0 ? 24 : 8;

    double work = (double)counters[COUNTER_SOLVED] * b3MaxInt( colorCount, regionColorCount );
    bool useRegions = gpu->forceRegions != 0 ? gpu->forceRegions > 0 : work > ( gpu->useRegions ? REGIONS_UNTIL : REGIONS_FROM );
    if ( useRegions != gpu->useRegions )
    {
        // (all contacts get new colors)
        gpu->useRegions = useRegions;
        gpu->nextSort = 0;
        gpu->colorLimit = OVERFLOW_COLOR;
        gpu->regionColorLimit = OVERFLOW_COLOR;
        gpu->colorRounds = 24;
    }

    if ( (int)counters[COUNTER_MOTIONS] > MOST_MOTIONS )
    {
        gpu->motionSpeed *= 1.25f;
    }
    else if ( (int)counters[COUNTER_MOTIONS] < MOST_MOTIONS / 2 )
    {
        gpu->motionSpeed = b3MaxFloat( gpu->motionSpeed / 1.25f, gpu->slowestMotion );
    }

    b3GpuStats* s = &gpu->stats;
    int collided = 0;
    for ( int i = 0; i < NARROW_PHASE_COUNT; ++i )
    {
        collided += (int)counters[i];
    }
    s->gpuContacts = gpu->poolHigh - gpu->poolFree;
    s->cpuContacts = gpu->solvedCpuContacts;
    s->solved = (int)counters[COUNTER_SOLVED];
    s->recycled = s->gpuContacts - collided;
    s->finished = gpu->fastCount;
    s->fast = (int)counters[COUNTER_FAST_BODIES];
    s->swept = (int)counters[COUNTER_SWEPT];
    s->frozen = (int)counters[COUNTER_FROZEN];
    s->added = (int)counters[COUNTER_ADDED];
    s->colors = b3MaxInt( colorCount, regionColorCount );
    s->overflow = overflow;
    float idle = gpuTakeIdle( gpu->device );
    s->idle = gpu->paced ? idle : 0.0f;
    s->markCount = gpuGetMarks( gpu->device, s->markNames, s->markMs, 32 );
    if ( gpu->printTimes )
    {
        printPassTimes( gpu, (int)counters[COUNTER_BETWEEN], colorCount, regionColorCount );
    }
    lap( gpu, "take results" );
}

int b3GpuGetFinalizeCount( const b3World* world )
{
    return world->gpu->fastCount;
}

int b3GpuPrepareFinalize( b3StepContext* context, int i )
{
    b3World* world = context->world;
    b3GpuWorld* gpu = world->gpu;
    const GpuFastBody* fast = (const GpuFastBody*)gpu->fastOut.mapped + i;
    int id = (int)fast->id;
    b3Body* body = world->bodies.data + id;
    // Where it was before the step, then how it moved in it.
    applyResult( world, body, (const b3GpuPose*)gpu->results[1 - gpu->current].mapped + id );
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
    b3GpuPose* result = (b3GpuPose*)gpu->results[gpu->current].mapped + sim->bodyId;
    *result = ( b3GpuPose ){
        sim->transform.q, sim->transform.p, gpu->resultStep, state->linearVelocity, body->sleepTime, state->angularVelocity,
        sim->flags | POSE_IS_NEWS };
    world->gpuTouched.bodies[sim->bodyId] = 1;
    b3AtomicStoreInt( world->gpuTouched.stale + sim->bodyId, 0 );
    if ( ( sim->flags & ( b3_isBullet | b3_isFast ) ) == ( b3_isBullet | b3_isFast ) )
    {
        // (b3SolveContinuous is still to come)
        b3AtomicFetchAddInt( &gpu->bulletCount, 1 );
    }
}

bool b3GpuKeepsBounds( b3World* world, int shapeId )
{
    if ( b3GpuIsStepping( world ) == false )
    {
        return false;
    }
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
            {
                b3GpuTakeFinalized( world, body->localIndex );
            }
        }
    }
    gpu->fastCount = 0;
    // (those of the finalize tasks aren't all)
    b3Array_Clear( world->bodyMoveEvents );
    world->gpuTouched.eventsDue = gpu->lost == false;
    lap( gpu, "end finalize" );
}

static b3ShapeId makeShapeId( const b3World* world, uint32_t id )
{
    return ( b3ShapeId ){ (int)id + 1, world->worldId, world->shapes.data[id].generation };
}

static b3ContactHitEvent makeHit( const b3World* world, const GpuHit* hit )
{
    const b3GpuWorld* gpu = world->gpu;
    b3BodyVelocity a = velocityBefore( gpu, (int)hit->bodyA ), b = velocityBefore( gpu, (int)hit->bodyB );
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
    if ( gpu == NULL || gpu->stepping == false || gpu->hitsApart )
    {
        return;
    }
    const GpuHit* hits = gpu->hitsOut.mapped;
    for ( int i = 0; i < gpu->hitCount; ++i )
    {
        b3Array_Push( world->contactHitEvents, makeHit( world, hits + i ) );
    }
}

void b3World_KeepGpuHits( b3WorldId worldId, bool apart )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world != NULL && world->gpu != NULL )
    {
        world->gpu->hitsApart = apart;
    }
}

int b3World_GetGpuHitCount( b3WorldId worldId )
{
    const b3World* world = b3GetUnlockedWorldFromId( worldId );
    return world != NULL && world->gpu != NULL && world->gpu->hitsApart ? world->gpu->hitCount : 0;
}

bool b3World_GetGpuHit( b3WorldId worldId, int index, b3ContactHitEvent* event )
{
    const b3World* world = b3GetUnlockedWorldFromId( worldId );
    const GpuHit* hit = (const GpuHit*)world->gpu->hitsOut.mapped + index;
    // (its shapes may be gone since)
    const b3Shape* shapes = world->shapes.data;
    if ( shapes[hit->shapeA].id != (int)hit->shapeA || shapes[hit->shapeB].id != (int)hit->shapeB )
    {
        return false;
    }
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
    b3World* world = b3GetWorldFromId( worldId );  // (it may be stepping)
    if ( world != NULL && world->gpu != NULL )
    {
        gpuHurry( world->gpu->device, true );
    }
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
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world == NULL || world->gpu == NULL )
    {
        return 0;
    }
    const GpuMotion* from = world->gpu->motionsOut.mapped;
    int count = 0;
    for ( int i = 0; i < world->gpu->motionCount && count < capacity; ++i )
    {
        GpuMotion m = from[i];
        // (shapes may have gone since the step)
        if ( world->shapes.data[m.shapeA].id == (int)m.shapeA && world->shapes.data[m.shapeB].id == (int)m.shapeB )
        {
            motions[count++] = ( b3GpuMotion ){
                makeShapeId( world, m.shapeA ), makeShapeId( world, m.shapeB ), m.position, m.normal, m.slip, m.impulse };
        }
    }
    return count;
}

b3GpuPoses b3World_GetGpuPoses( b3WorldId worldId )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    b3GpuPoses poses = { 0 };
    if ( world != NULL && world->gpu != NULL && world->gpu->active && world->gpu->stats.active )
    {
        const b3GpuWorld* gpu = world->gpu;
        poses.last = gpu->results[gpu->current].mapped;
        poses.before = gpu->results[1 - gpu->current].mapped;
        poses.step = gpu->resultStep;
        poses.count = b3MinInt( world->bodies.count, (int)( gpu->results[0].size / sizeof( b3GpuPose ) ) );
    }
    return poses;
}

void* b3World_ShareGpuPoses( b3WorldId worldId )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world == NULL || world->gpu == NULL || world->gpu->active == false || world->gpu->stats.active == false )
    {
        return NULL;
    }
    return gpuShare( world->gpu->device, &world->gpu->results[world->gpu->current] );
}

// --- making and unmaking ---

bool b3World_EnableGpu( b3WorldId worldId, int minContacts, char* error, int errorCapacity )
{
    b3World* world = b3GetUnlockedWorldFromId( worldId );
    if ( world == NULL )
    {
        return false;
    }
    if ( world->gpu == NULL )
    {
        GpuDevice* device = gpuCreateDevice( error, errorCapacity );
        return device != NULL && b3World_EnableGpuWith( worldId, minContacts, device );
    }
    world->gpu->minContacts = b3MaxInt( minContacts, 1 );
    return true;
}

GpuDevice* b3CreateGpuDevice( char* error, int errorCapacity )
{
    return gpuCreateDevice( error, errorCapacity );
}

void b3DestroyGpuDevice( GpuDevice* device )
{
    if ( device != NULL )
    {
        gpuDestroyDevice( device );
    }
}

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
        // (to compare: BOX3D_GPU_REGIONS=0 solves all contacts color by color, 1 always by region. BOX3D_GPU_TIMES=1 prints what each pass takes)
        const char* regions = getenv( "BOX3D_GPU_REGIONS" );
        world->gpu->forceRegions = regions == NULL ? 0 : regions[0] != '0' ? 1 : -1;
        world->gpu->printTimes = getenv( "BOX3D_GPU_TIMES" ) != NULL;
        // (BOX3D_GPU_FREEZE=0: every body is solved, also those that lie still)
        const char* freeze = getenv( "BOX3D_GPU_FREEZE" );
        world->gpu->neverFreeze = freeze != NULL && atoi( freeze ) == 0;
        snprintf( world->gpu->stats.device, sizeof( world->gpu->stats.device ), "%s", gpuDeviceName( device ) );
        b3GpuForget( world );
    }
    if ( world != NULL )
    {
        world->gpu->minContacts = b3MaxInt( minContacts, 1 );
    }
    return world != NULL;
}

void b3GpuDestroy( b3World* world )
{
    b3GpuWorld* gpu = world->gpu;
    if ( gpu == NULL )
    {
        return;
    }
    gpuWait( gpu->device );
    GpuBuffer* buffers[] = {
        &gpu->bodies, &gpu->states, &gpu->masses, &gpu->bodyProps, &gpu->awakeBodies, &gpu->shapes, &gpu->aabbs,
        &gpu->hullData, &gpu->staticNodes, &gpu->contacts, &gpu->contactStates, &gpu->manifolds, &gpu->pool,
        &gpu->constraints, &gpu->frictionConstraints, &gpu->impulses, &gpu->solverStates, &gpu->unpushed, &gpu->grid, &gpu->gridBoxes, &gpu->pairTable, &gpu->bodyColors,
        &gpu->claims,
        &gpu->colorContacts, &gpu->lists, &gpu->counters, &gpu->args, &gpu->params, &gpu->poseUpload,
        &gpu->propsUpload, &gpu->seedUpload, &gpu->seedManifoldUpload, &gpu->collideUpload, &gpu->solveUpload,
        &gpu->countersOut, &gpu->results[0], &gpu->results[1], &gpu->boxesOut, &gpu->fastOut, &gpu->impulsesOut, &gpu->hitsOut, &gpu->motionsOut, &gpu->wakesOut,
        &gpu->keptOut,
    };
    for ( int i = 0; i < (int)( sizeof( buffers ) / sizeof( buffers[0] ) ); ++i )
    {
        gpuFreeBuffer( gpu->device, buffers[i] );
    }
    gpuDestroyDevice( gpu->device );

#define FREE_ARRAY( data, count, size )                                                                                \
    if ( ( data ) != NULL )                                                                                            \
    b3Free( data, (size_t)( count ) * ( size ) )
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
