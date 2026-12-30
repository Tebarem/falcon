// Box3D on the GPU: unified compact SoA/aligned structs shared by host (gpu_world.c) and all
// shaders, deterministic math primitives (det_math.slang), and tile-LDS + boundary solver layout.
// Every struct avoids naked float3 members so DXIL, SPIR-V, MSL, and WGSL are byte-identical.
// Every kernel binds at most 8 read-only and 8 read-write storage buffers (SDL_GPU / WebGPU parity).
#pragma once
#include "det_math.slang"

static const float FLT_MAX = 3.402823466e+38;
static const float FLT_EPS = 1.192092896e-07;
static const float TINY = 1.17549435e-35;  // 1000 * FLT_MIN

static const uint BODY_FAST = 0x2;
static const uint BODY_BULLET = 0x4;
static const uint BODY_SPEED_CAPPED = 0x8;
static const uint BODY_HAD_TOI = 0x10;
static const uint BODY_FAST_ROTATION = 0x20;
static const uint BODY_DYNAMIC = 0x80;
static const uint BODY_GYROSCOPIC = 0x800;
// Engine GPU flags:
static const uint BODY_STATIC = 1u << 31;
static const uint BODY_ASLEEP = 1u << 30;
static const uint BODY_ASLEEP_DYNAMIC = 1u << 29;
static const uint BODY_AWAKE = 1u << 28;
static const uint BODY_ON_CPU = 1u << 27;
static const uint BODY_HANDED_OVER = 1u << 26;
static const uint BODY_FROZEN = 1u << 25;

static const uint SHAPE_CAPSULE = 0;
static const uint SHAPE_HULL = 3;
static const uint SHAPE_SPHERE = 5;
static const uint SHAPE_BOX = 6;  // Analytical OBB: zero hullData reads!

static const uint SHAPE_CAN_RECYCLE = 1;
static const uint SHAPE_HIT_EVENTS = 2;
static const uint SHAPE_LARGE_FACES = 4;
static const uint SHAPE_NO_PAIRS = 8;
static const uint SHAPE_BOUNDED = 16;

// Tile-LDS + Mass-Split Boundary Solver constants
static const uint TILE_SIZE = 64;          // 64 bodies per tile (1 workgroup = 64 threads)
static const uint K_LDS_CONTACTS = 512;    // max intra-tile constraints solved in LDS (whole dense tile spills to boundary)
static const uint TILE_COLOR_COUNT = 16;   // deterministic 16-color bitmask graph coloring inside LDS
static const uint OVERFLOW_COLOR = 15;
static const uint COLOR_COUNT = 16;
static const uint NO_TILE = 0xFFFFFFFFu;
static const uint NO_REGION = 0xFFFFFFFFu;
static const uint NO_SHAPE = 0xFFFFFFFFu;

// --- Core per-body structs (16B aligned, no naked float3) ---

struct Body
{
    float4 q;
    float4 pFlags;       // xyz = origin pos, w = asfloat(flags)
    float4 centerSleep;  // xyz = COM pos, w = sleepTime
    float4 maxExt;       // xyz = maxExtent, w = 0
    property float3 p
    {
        get { return pFlags.xyz; }
        set { pFlags = float4(newValue, pFlags.w); }
    }
    property uint flags
    {
        get { return asuint(pFlags.w); }
        set { pFlags = float4(pFlags.xyz, asfloat(newValue)); }
    }
    property float3 center
    {
        get { return centerSleep.xyz; }
        set { centerSleep = float4(newValue, centerSleep.w); }
    }
    property float sleepTime
    {
        get { return centerSleep.w; }
        set { centerSleep = float4(centerSleep.xyz, newValue); }
    }
    property float3 maxExtent
    {
        get { return maxExt.xyz; }
        set { maxExt = float4(newValue, maxExt.w); }
    }
    property uint headShape
    {
        get { return asuint(maxExt.w); }
        set { maxExt = float4(maxExt.xyz, asfloat(newValue)); }
    }
};

// Hot solver state: 64 bytes = 1 cache line (64 bodies = 4 KB LDS!).
struct State
{
    float4 vInvM;  // xyz = linear velocity, w = invMass
    float4 wI0;    // xyz = angular velocity, w = asfloat(i0: half xx, xy)
    float4 dpI1;   // xyz = deltaPosition, w = asfloat(i1: half xz, yy)
    float4 dqI2;   // xyz = deltaQuat.xyz (w >= 0), w = asfloat(i2: half yz, zz)
    property float3 v
    {
        get { return vInvM.xyz; }
        set { vInvM = float4(newValue, vInvM.w); }
    }
    property float invMass
    {
        get { return vInvM.w; }
        set { vInvM = float4(vInvM.xyz, newValue); }
    }
    property float3 w
    {
        get { return wI0.xyz; }
        set { wI0 = float4(newValue, wI0.w); }
    }
    property uint i0
    {
        get { return asuint(wI0.w); }
        set { wI0 = float4(wI0.xyz, asfloat(newValue)); }
    }
    property float3 dp
    {
        get { return dpI1.xyz; }
        set { dpI1 = float4(newValue, dpI1.w); }
    }
    property uint i1
    {
        get { return asuint(dpI1.w); }
        set { dpI1 = float4(dpI1.xyz, asfloat(newValue)); }
    }
    property float3 dq
    {
        get { return dqI2.xyz; }
        set { dqI2 = float4(newValue, dqI2.w); }
    }
    property uint i2
    {
        get { return asuint(dqI2.w); }
        set { dqI2 = float4(dqI2.xyz, asfloat(newValue)); }
    }
};

struct BodyResult
{
    float4 q;
    float4 pStep;  // xyz = p, w = asfloat(step)
    float4 vSleep; // xyz = v, w = sleepTime
    float4 wFlags; // xyz = w, w = asfloat(flags)
    property float3 p
    {
        get { return pStep.xyz; }
        set { pStep = float4(newValue, pStep.w); }
    }
    property uint step
    {
        get { return asuint(pStep.w); }
        set { pStep = float4(pStep.xyz, asfloat(newValue)); }
    }
    property float3 v
    {
        get { return vSleep.xyz; }
        set { vSleep = float4(newValue, vSleep.w); }
    }
    property float sleepTime
    {
        get { return vSleep.w; }
        set { vSleep = float4(vSleep.xyz, newValue); }
    }
    property float3 w
    {
        get { return wFlags.xyz; }
        set { wFlags = float4(newValue, wFlags.w); }
    }
    property uint flags
    {
        get { return asuint(wFlags.w); }
        set { wFlags = float4(wFlags.xyz, asfloat(newValue)); }
    }
};

struct FastBody
{
    float4 vPad;
    float4 wPad;
    float4 dpFlags;
    float4 dq;
    uint4 idPad;
};

struct Mass
{
    float invMass;
    float ixx, ixy, ixz, iyy, iyz, izz;
    uint flags;
};

// Cold per-body properties (160B): never touched inside contact inner loops.
struct BodyProps
{
    float4 localCenterInvM;  // xyz = localCenter, w = invMass
    float4 maxExtLinDamp;    // xyz = maxExtent, w = linearDamping
    float vxx, vxy, vxz, vyy, vyz, vzz;
    float angularDamping;
    float gravityScale;
    float ixx, ixy, ixz, iyy, iyz, izz;
    float sleepSpeed;
    float fastMotion;
    float4 forceId;   // xyz = force, w = asfloat(id)
    float4 torquePad; // xyz = torque
    float4 stillQ;
    float4 stillCenterTime;  // xyz = stillCenter, w = stillTime
    property float3 localCenter
    {
        get { return localCenterInvM.xyz; }
        set { localCenterInvM = float4(newValue, localCenterInvM.w); }
    }
    property float invMass
    {
        get { return localCenterInvM.w; }
        set { localCenterInvM = float4(localCenterInvM.xyz, newValue); }
    }
    property float3 maxExtent
    {
        get { return maxExtLinDamp.xyz; }
        set { maxExtLinDamp = float4(newValue, maxExtLinDamp.w); }
    }
    property float linearDamping
    {
        get { return maxExtLinDamp.w; }
        set { maxExtLinDamp = float4(maxExtLinDamp.xyz, newValue); }
    }
    property float3 force
    {
        get { return forceId.xyz; }
        set { forceId = float4(newValue, forceId.w); }
    }
    property uint id
    {
        get { return asuint(forceId.w); }
        set { forceId = float4(forceId.xyz, asfloat(newValue)); }
    }
    property float3 torque
    {
        get { return torquePad.xyz; }
        set { torquePad = float4(newValue, torquePad.w); }
    }
    property uint headShape
    {
        get { return asuint(torquePad.w); }
        set { torquePad = float4(torquePad.xyz, asfloat(newValue)); }
    }
    property float3 stillCenter
    {
        get { return stillCenterTime.xyz; }
        set { stillCenterTime = float4(newValue, stillCenterTime.w); }
    }
    property float stillTime
    {
        get { return stillCenterTime.w; }
        set { stillCenterTime = float4(stillCenterTime.xyz, newValue); }
    }
};

struct BodyPose
{
    float4 q;
    float4 centerId;
    float4 vFlags;
    float4 wSleep;
    property float3 center { get { return centerId.xyz; } }
    property uint id { get { return asuint(centerId.w); } }
    property float3 v { get { return vFlags.xyz; } }
    property uint flags { get { return asuint(vFlags.w); } }
    property float3 w { get { return wSleep.xyz; } }
    property float sleepTime { get { return wSleep.w; } }
};

// --- Split hot/cold shape representation ---
// Hot ShapeGeom (64B = 1 cache line): analytical SPHERE, CAPSULE, BOX (OBB, zero hullData!), and HULL.
struct ShapeGeom
{
    float4 p0;  // sphere: (center, r) | capsule: (c1, r) | box: (halfExtents, 0) | hull: (aabbMin, 0)
    float4 p1;  // sphere: (center, 0) | capsule: (c2, 0) | box: (localCenter, 0) | hull: (aabbMax, 0)
    float4 q;   // box: local orientation quaternion | others: (0,0,0,1)
    uint4 meta; // x = bodyId, y = type, z = flags (SHAPE_*), w = hullOffset (in uint4s)
    property float3 c1 { get { return p0.xyz; } }
    property float radius { get { return p0.w; } }
    property float3 c2 { get { return p1.xyz; } }
    property float3 halfExtents { get { return p0.xyz; } }
    property float3 boxCenter { get { return p1.xyz; } }
    property uint body { get { return meta.x; } }
    property uint type { get { return meta.y; } }
    property uint flags { get { return meta.z; } }
    property uint hull { get { return meta.w; } }
    property uint nextShape { get { return asuint(p1.w); } }
};

// Cold ShapeMat (64B): material & filtering, only read when shapes actually overlap.
struct ShapeMat
{
    float friction, restitution, rollingResistance, rollingRadius;
    float4 tangentFast;  // xyz = tangentVelocity, w = fastMotion
    uint4 filter;        // x = category.x, y = category.y, z = mask.x, w = mask.y
    int group;
    uint born, changed;
    float margin;
    property float3 tangentVelocity { get { return tangentFast.xyz; } }
    property float fastMotion { get { return tangentFast.w; } }
    property uint2 category { get { return filter.xy; } }
    property uint2 mask { get { return filter.zw; } }
};

// Combined upload record (128B): split into ShapeGeom + ShapeMat in uploadShapes.
struct ShapeUpload
{
    ShapeGeom geom;
    ShapeMat mat;
    uint id, pad0, pad1, pad2;
};

struct TreeNode
{
    float lowers[3];
    property float3 lower
    {
        get { return float3(lowers[0], lowers[1], lowers[2]); }
        set { lowers[0] = newValue.x; lowers[1] = newValue.y; lowers[2] = newValue.z; }
    }
    float uppers[3];
    property float3 upper
    {
        get { return float3(uppers[0], uppers[1], uppers[2]); }
        set { uppers[0] = newValue.x; uppers[1] = newValue.y; uppers[2] = newValue.z; }
    }
    uint flagIndex;
    uint shape;
};
static const uint LEAF_NODE = 1u << 31;
static const uint NODE_INDEX = ~(3u << 30);

struct Aabb
{
    float4 lowerId;
    float4 upperMoved;
    property float3 lower
    {
        get { return lowerId.xyz; }
        set { lowerId = float4(newValue, lowerId.w); }
    }
    property uint id
    {
        get { return asuint(lowerId.w); }
        set { lowerId = float4(lowerId.xyz, asfloat(newValue)); }
    }
    property float3 upper
    {
        get { return upperMoved.xyz; }
        set { upperMoved = float4(newValue, upperMoved.w); }
    }
    property uint moved
    {
        get { return asuint(upperMoved.w); }
        set { upperMoved = float4(upperMoved.xyz, asfloat(newValue)); }
    }
};

// Compact 64B warm-start hash table entry (touching contacts only, ping-pong warmPrev -> warmCurr).
// For pointCount == 1 (spheres/capsules/edges): normalImp.x = normal impulse, normalImp.yzw = rolling impulse.
// For pointCount > 1 (boxes/hulls): normalImp.xyzw = all 4 exact FP32 normal impulses.
struct WarmEntry
{
    uint keyLo;        // min(shapeA, shapeB) + 1 (0 = empty)
    uint keyHi;        // max(shapeA, shapeB)
    uint packedNormal; // detPackNormal(worldNormal)
    uint twistMeta;    // low 16: detF32ToF16(twist), bits 16..18: pointCount
    float4 normalImp;  // count == 1: (n0, roll.x, roll.y, roll.z); count > 1: (n0, n1, n2, n3)
    uint4 pairIds;     // exact 32-bit feature IDs m.pair[0..3]
    uint4 worldFric;   // xy = detPackHalves(float4(worldFriction, 0.0)), zw = 0
};

// --- Solver constraints (compact, unified for intra-tile LDS & boundary mass-split Jacobi) ---

struct Constraint
{
    uint bodyA, bodyB;  // solver indices (or sorted index if dynamic, bodyId if static/frozen)
    uint info;          // points, flags, moreCount, scaleA/scaleB indicator
    uint normal;        // detPackNormal(normal)
    uint anchorWords[6];
    uint3 anchors(uint pair)
    {
        return uint3(anchorWords[3 * pair], anchorWords[3 * pair + 1], anchorWords[3 * pair + 2]);
    }
    [mutating] void setAnchors(uint pair, uint3 value)
    {
        anchorWords[3 * pair] = value.x;
        anchorWords[3 * pair + 1] = value.y;
        anchorWords[3 * pair + 2] = value.z;
    }
    uint2 separation;
    uint2 normalMass;
    uint2 offset;
};
static const uint CONSTRAINT_POINTS = 7u;
static const uint CONSTRAINT_STATIC = 8u;
static const uint CONSTRAINT_DYNAMIC_A = 16u;
static const uint CONSTRAINT_DYNAMIC_B = 32u;
static const uint CONSTRAINT_BOUNCY = 64u;
static const uint CONSTRAINT_ANCHOR_B = 128u;
static const uint CONSTRAINT_HIT_EVENTS = 256u;
static const uint CONSTRAINT_BOUNDARY = 512u;
static const uint CONSTRAINT_MORE_SHIFT = 16u;

struct FrictionConstraint
{
    uint2 center;           // anchors midpoint (xyz) + friction (w), half floats
    uint tangentVelocity;   // t1, t2 half floats
    uint materials;         // restitution, rollingResistance half floats
    uint2 mass;             // tangent mass xx, xy, yy, twist half floats
    uint2 relativeVelocity; // per-point initial normal velocity, half floats
};

struct Impulses
{
    float4 normal;
    float4 totalNormal;
    float2 friction;
    float twist;
    uint restitution0;
    float3 rolling;
    uint restitution1;
};

// Canonical contact metadata (32B) for feature-matched warm-start storage & hit/motion events.
struct ContactMeta
{
    uint shapeA, shapeB;
    uint bodyA, bodyB;  // original body IDs
    uint4 pairIds;      // exact 32-bit feature IDs m.pair[0..3]
};

// Fixed-point 32-bit modular boundary impulse delta (32B per body, order-independent InterlockedAdd!).
struct BoundaryDelta
{
    int dvx, dvy, dvz, pad0;
    int dwx, dwy, dwz, pad1;
};

struct CpuContact
{
    uint bodyA, bodyB;
    uint manifoldStart, manifoldCount;
    float friction, restitution, rollingResistance;
    uint color;
    float4 tangentVelocityPad;
    property float3 tangentVelocity { get { return tangentVelocityPad.xyz; } }
};

struct CpuImpulse
{
    float4 frictionTwist;
    float4 rollingPad;
    float4 normal;
    float4 totalNormal;
    float4 normalVelocity;
};

struct ManifoldPoint
{
    float anchorAs[3];
    property float3 anchorA
    {
        get { return float3(anchorAs[0], anchorAs[1], anchorAs[2]); }
        set { anchorAs[0] = newValue.x; anchorAs[1] = newValue.y; anchorAs[2] = newValue.z; }
    }
    float separation;
    float baseSeparation;
    uint featureId;
};

struct Manifold
{
    float4 normalTwist;
    float4 frictionCount;
    float4 rollingPad;
    float4 normalImpulse;
    float4 totalNormalImpulse;
    float4 normalVelocity;
    float4 offsetPad;
    ManifoldPoint points[4];
    property float3 normal { get { return normalTwist.xyz; } }
    property float twistImpulse { get { return normalTwist.w; } }
    property float3 frictionImpulse { get { return frictionCount.xyz; } }
    property uint pointCount { get { return asuint(frictionCount.w); } }
    property float3 rollingImpulse { get { return rollingPad.xyz; } }
    property float3 offset { get { return offsetPad.xyz; } }
};

struct Hit
{
    uint shapeA, shapeB;
    float speed;
    uint bodyA;
    float4 pointBodyB;
    float4 normalPad;
};

struct Motion
{
    uint shapeA, shapeB;
    float slip;
    float impulse;
    float4 positionPad;
    float4 normalPad;
};

// Constants of a step (256B aligned).
struct StepParams
{
    float h, invH;
    float contactSpeed;
    float restitutionThreshold;
    float dynamicBias, dynamicMass, dynamicImpulse;
    float maxLinearSpeed;
    float staticBias, staticMass, staticImpulse;
    float maxAngularSpeed;
    float4 gravitySlop;      // xyz = gravity, w = linearSlop
    float recycleDistance;
    float hitThreshold;
    float warmStart;
    uint propagateRestitution;
    uint listStride;
    uint cpuContactCount;
    uint cpuManifoldCount;
    uint cpuOverflowStart, cpuOverflowCount;
    uint step;
    uint findAll;
    float cellSize;
    uint gridMask;
    uint warmMask;
    uint constraintCapacity;
    uint bodyStride;
    uint shapeStride;
    float motionSpeed;
    float dt;
    uint rules;          // RULE_*
    uint frozenGridMask;
    uint frozenCount;
    uint activeCount;
    uint tileCount;
    uint worldFlags;
    // Offsets into lists[] (in uints) for zero-bloat packing:
    uint offActiveIds;
    uint offSortKeys;
    uint offSortIds;
    uint offHullQueue;
    uint offBouncyList;
    uint offIntraRaw;       // 2 uints per entry (constraintIdx, tileId)
    uint offBoundaryList;   // 1 uint per entry (constraintIdx)
    uint offRoundQueue;     // 2 uints per entry (shapeA, shapeB)
    uint offBoxQueue;       // 2 uints per entry (shapeA, shapeB)
    float invCellSize;
    float invDt;
    float killY;
    float waterTop;
    property float3 gravity { get { return gravitySlop.xyz; } }
    property float linearSlop { get { return gravitySlop.w; } }
};

static const uint RULE_SLEEP = 1u;
static const uint RULE_CONTINUOUS = 2u;
static const uint RULE_FREEZE = 4u;
static const uint RULE_THAW_ALL = 8u;
static const uint WORLD_HAS_STATIC = 1u;
static const uint WORLD_HAS_FROZEN = 2u;
static const uint WORLD_HAS_KILL_Y = 4u;
static const uint WORLD_HAS_WATER = 8u;
static const uint WORLD_HASH_REQUEST = 16u;

static const float TIME_TO_FREEZE = 0.5;
static const float TIME_TO_SLEEP = 0.5;
static const float STILL_WAY = 0.012;
static const float LOOSE_TIME = TIME_TO_FREEZE - 0.1;

static const uint IS_MOVING = 1u, IS_FAST = 2u, NEAR_MOVING = 4u, NEAR_FAST = 8u;
static const uint IS_FROZEN = 16u, THAWED = 32u, IS_STILL = 64u, IS_ACTIVE = 128u;
static const uint MOST_HITS = 4096u;
static const uint MOST_MOTIONS = 1024u;
static const uint MOST_WAKES = 1024u;

struct Push
{
    uint count, start, a, b;
};

#ifdef FALCON_PORTABLE
[[vk::binding(1, 1)]] ConstantBuffer<Push> push : register(b0);
#else
[[vk::push_constant]] ConstantBuffer<Push> push : register(b0);
#endif
[[vk::binding(0, 1)]] ConstantBuffer<StepParams> params : register(b1);

// --- Unified Storage Buffer Slots (u0..u23, t0..t4) ---
[[vk::binding(0, 0)]] RWStructuredBuffer<Body> bodies : register(u0);
[[vk::binding(1, 0)]] RWStructuredBuffer<State> states : register(u1);
[[vk::binding(2, 0)]] RWStructuredBuffer<Mass> masses : register(u2);
[[vk::binding(3, 0)]] RWStructuredBuffer<BodyProps> bodyProps : register(u3);
[[vk::binding(4, 0)]] RWStructuredBuffer<ShapeGeom> shapes : register(u4);
[[vk::binding(5, 0)]] RWStructuredBuffer<ShapeMat> shapeMats : register(u5);
[[vk::binding(6, 0)]] RWStructuredBuffer<Aabb> aabbs : register(u6);
[[vk::binding(8, 0)]] RWStructuredBuffer<uint4> contactData : register(u8);
[[vk::binding(11, 0)]] RWStructuredBuffer<uint> lists : register(u11);
[[vk::binding(12, 0)]] RWStructuredBuffer<uint> counters : register(u12);
// u13: awakeBodies / args / contactMeta (per-pass)
// u14: resultsOut / boxesOut / hitsOut / motionsOut / impulsesOut / wordsOut / contactMeta (per-pass)
// u15: fastOut / wakesOut / fellOut / wetOut (per-pass)
[[vk::binding(21, 0)]] RWStructuredBuffer<WarmEntry> warmPrev : register(u16);
[[vk::binding(22, 0)]] RWStructuredBuffer<WarmEntry> warmCurr : register(u17);
#ifdef FALCON_WGSL
[[vk::binding(22, 0)]] RWStructuredBuffer<uint> warmCurrWords : register(u17);
#endif
[[vk::binding(23, 0)]] RWStructuredBuffer<uint> grid : register(u18);
[[vk::binding(24, 0)]] RWStructuredBuffer<uint> frozenGrid : register(u19);
[[vk::binding(25, 0)]] RWStructuredBuffer<State> solverStates : register(u20);
[[vk::binding(26, 0)]] RWStructuredBuffer<uint> intraContacts : register(u21);
[[vk::binding(27, 0)]] RWStructuredBuffer<BoundaryDelta> boundaryDelta : register(u22);
#ifdef FALCON_WGSL
[[vk::binding(27, 0)]] RWStructuredBuffer<uint> boundaryDeltaWords : register(u22);
#define EXCHANGE_IF(buffer, index, expected, value, was) buffer.fxExchangeIf(index, expected, value, was)
#else
#define EXCHANGE_IF(buffer, index, expected, value, was) InterlockedCompareExchange(buffer[index], expected, value, was)
#endif
[[vk::binding(28, 0)]] RWStructuredBuffer<uint> tileMap : register(u23);

// Packed contact data layout in contactData[] (12 uint4s = 192B per constraint):
// [0..3] Constraint (64B), [4..5] FrictionConstraint (32B), [6..9] Impulses (64B), [10..11] ContactMeta (32B).
static const uint CONTACT_STRIDE_U4 = 12u;

Constraint loadConstraint(uint mi)
{
    uint b = mi * CONTACT_STRIDE_U4;
    uint4 q0 = contactData[b + 0u];
    uint4 q1 = contactData[b + 1u];
    uint4 q2 = contactData[b + 2u];
    uint4 q3 = contactData[b + 3u];
    Constraint c;
    c.bodyA = q0.x; c.bodyB = q0.y; c.info = q0.z; c.normal = q0.w;
    c.anchorWords[0] = q1.x; c.anchorWords[1] = q1.y; c.anchorWords[2] = q1.z; c.anchorWords[3] = q1.w;
    c.anchorWords[4] = q2.x; c.anchorWords[5] = q2.y; c.separation = q2.zw;
    c.normalMass = q3.xy; c.offset = q3.zw;
    return c;
}
void storeConstraint(uint mi, Constraint c)
{
    uint b = mi * CONTACT_STRIDE_U4;
    contactData[b + 0u] = uint4(c.bodyA, c.bodyB, c.info, c.normal);
    contactData[b + 1u] = uint4(c.anchorWords[0], c.anchorWords[1], c.anchorWords[2], c.anchorWords[3]);
    contactData[b + 2u] = uint4(c.anchorWords[4], c.anchorWords[5], c.separation.x, c.separation.y);
    contactData[b + 3u] = uint4(c.normalMass.x, c.normalMass.y, c.offset.x, c.offset.y);
}
FrictionConstraint loadFriction(uint mi)
{
    uint b = mi * CONTACT_STRIDE_U4;
    uint4 q4 = contactData[b + 4u];
    uint4 q5 = contactData[b + 5u];
    FrictionConstraint f;
    f.center = q4.xy; f.tangentVelocity = q4.z; f.materials = q4.w;
    f.mass = q5.xy; f.relativeVelocity = q5.zw;
    return f;
}
void storeFriction(uint mi, FrictionConstraint f)
{
    uint b = mi * CONTACT_STRIDE_U4;
    contactData[b + 4u] = uint4(f.center.x, f.center.y, f.tangentVelocity, f.materials);
    contactData[b + 5u] = uint4(f.mass.x, f.mass.y, f.relativeVelocity.x, f.relativeVelocity.y);
}
Impulses loadImpulses(uint mi)
{
    uint b = mi * CONTACT_STRIDE_U4;
    uint4 q6 = contactData[b + 6u];
    uint4 q7 = contactData[b + 7u];
    uint4 q8 = contactData[b + 8u];
    uint4 q9 = contactData[b + 9u];
    Impulses s;
    s.normal = asfloat(q6);
    s.totalNormal = asfloat(q7);
    s.friction = float2(asfloat(q8.x), asfloat(q8.y));
    s.twist = asfloat(q8.z);
    s.restitution0 = q8.w;
    s.rolling = float3(asfloat(q9.x), asfloat(q9.y), asfloat(q9.z));
    s.restitution1 = q9.w;
    return s;
}
void storeImpulses(uint mi, Impulses s)
{
    uint b = mi * CONTACT_STRIDE_U4;
    contactData[b + 6u] = asuint(s.normal);
    contactData[b + 7u] = asuint(s.totalNormal);
    contactData[b + 8u] = uint4(asuint(s.friction.x), asuint(s.friction.y), asuint(s.twist), s.restitution0);
    contactData[b + 9u] = uint4(asuint(s.rolling.x), asuint(s.rolling.y), asuint(s.rolling.z), s.restitution1);
}
ContactMeta loadContactMeta(uint mi)
{
    uint b = mi * CONTACT_STRIDE_U4;
    uint4 q10 = contactData[b + 10u];
    ContactMeta m;
    m.shapeA = q10.x; m.shapeB = q10.y; m.bodyA = q10.z; m.bodyB = q10.w;
    m.pairIds = contactData[b + 11u];
    return m;
}
void storeContactMeta(uint mi, ContactMeta m)
{
    uint b = mi * CONTACT_STRIDE_U4;
    contactData[b + 10u] = uint4(m.shapeA, m.shapeB, m.bodyA, m.bodyB);
    contactData[b + 11u] = m.pairIds;
}

[[vk::binding(16, 0)]] StructuredBuffer<uint4> hullData : register(t0);

// --- Counters layout (COUNTERS_COUNT = 256 words) ---
static const uint CTR_ACTIVE = 0u;           // active dynamic bodies (sorted)
static const uint CTR_TILES = 1u;            // ceil(CTR_ACTIVE / TILE_SIZE)
static const uint CTR_CONSTRAINTS = 2u;      // total emitted constraints (after cpuManifoldCount)
static const uint CTR_INTRA_RAW = 3u;        // raw intra-tile constraints emitted
static const uint CTR_BOUNDARY = 4u;         // boundary constraints (cross-tile + spilled intra)
static const uint CTR_HULL_QUEUE = 5u;       // arbitrary convex hull pairs needing GJK/SAT overflow pass
static const uint CTR_BOUNCY = 6u;           // constraints with restitution > 0 & closing velocity
static const uint CTR_LARGE = 7u;            // shapes too large for active grid
static const uint CTR_HITS = 8u;
static const uint CTR_RESTITUTION = 9u;
static const uint CTR_MOTIONS = 10u;
static const uint CTR_WAKES = 11u;
static const uint CTR_DROPPED = 12u;
static const uint CTR_FROZEN = 13u;
static const uint CTR_FROZEN_CHANGED = 14u;
static const uint CTR_RESTING = 15u;
static const uint CTR_MOVING = 16u;
static const uint CTR_FAST = 17u;
static const uint CTR_RESTFUL = 18u;
static const uint CTR_FAST_BODIES = 19u;
static const uint CTR_FAST_SHAPES = 20u;
static const uint CTR_SWEPT = 21u;
static const uint CTR_FELL = 22u;
static const uint CTR_WET = 23u;
static const uint CTR_WARM_USED = 24u;
static const uint CTR_SOLVED = 25u;
static const uint CTR_ROUND_QUEUE = 26u;
static const uint CTR_BOX_QUEUE = 27u;
static const uint CTR_WARM_WRITTEN = 28u;
static const uint BND_COLOR_COUNT = 20u;
static const uint BND_COLOR_ROUNDS = 12u;

static const uint CTR_SIZES = 32u;  // 256 size buckets [32..287]
static const uint CTR_BND_COLOR_SIZE = 288u;    // 21 slots: 288..308 (0..19 colored, 20 overflow)
static const uint CTR_BND_COLOR_START = 309u;   // 21 slots: 309..329
static const uint CTR_BND_COLOR_CURSOR = 330u;  // 21 slots: 330..350
static const uint COUNTER_COUNT = 384u;

// Indirect dispatch argument slots (16B each):
static const uint ARGS_ACTIVE = 0u;
static const uint ARGS_TILES = 1u;
static const uint ARGS_HULL_QUEUE = 2u;
static const uint ARGS_BOUNDARY = 3u;
static const uint ARGS_BOUNCY = 4u;
static const uint ARGS_INTRA_RAW = 5u;
static const uint ARGS_CONSTRAINTS = 6u;
static const uint ARGS_FAST_BODIES = 7u;
static const uint ARGS_FAST_SHAPES = 8u;
static const uint ARGS_LARGE = 9u;
static const uint ARGS_ROUND_QUEUE = 10u;
static const uint ARGS_BOX_QUEUE = 11u;
static const uint ARGS_WARM_CLEAR = 12u;
static const uint ARGS_FROZEN_CELLS = 13u;
static const uint ARGS_FROZEN_SHAPES = 14u;
static const uint ARGS_FROZEN_BROAD = 15u;
static const uint ARGS_BND_COLOR = 16u;  // 21 slots: 16..35 colors 0..19, 36 overflow 20
static const uint ARGS_COUNT = 37u;

// tileMap[] sub-regions (offset by params.bodyStride):
// [0 .. bodyStride)                    : bodyStill[bodyId] (persistent across steps!)
// [bodyStride .. 2*bodyStride)         : bodyToSorted[bodyId] (NO_TILE if not active)
// [2*bodyStride .. 3*bodyStride)       : sortedToBody[sortedIdx] (NO_TILE if padding)
// [3*bodyStride .. 4*bodyStride)       : boundaryDegree[sortedIdx] (atomic count of boundary constraints)
// [4*bodyStride .. 5*bodyStride)       : tileContactCount[tileId] (atomic count of intra contacts)
// [5*bodyStride .. 6*bodyStride)       : tileContactOffset[tileId] (prefix sum of clamped counts)
// [6*bodyStride .. 7*bodyStride)       : tileContactCursor[tileId] (scatter cursor)
// [7*bodyStride .. 8*bodyStride)       : wayBits[bodyId] (continuous sweep fraction)
// [8*bodyStride .. 9*bodyStride)       : tileActiveCounts[tileId] (final clamped count <= K_LDS_CONTACTS)
uint bodyStillAt(uint bodyId) { return bodyId; }
uint bodyToSortedAt(uint bodyId) { return params.bodyStride + bodyId; }
uint sortedToBodyAt(uint sortedIdx) { return 2u * params.bodyStride + sortedIdx; }
uint bodyToSorted(uint bodyId) { return tileMap[bodyToSortedAt(bodyId)]; }
uint sortedToBody(uint sortedIdx) { return tileMap[sortedToBodyAt(sortedIdx)]; }
uint solverOf(uint bodyId)
{
    uint s = tileMap[bodyToSortedAt(bodyId)];
    return s != NO_TILE ? s : (params.bodyStride + bodyId);
}
uint boundaryDegAt(uint sortedIdx) { return 3u * params.bodyStride + sortedIdx; }
uint tileCountAt(uint tileId) { return 4u * params.bodyStride + tileId; }
uint tileOffsetAt(uint tileId) { return 5u * params.bodyStride + tileId; }
uint tileCursorAt(uint tileId) { return 6u * params.bodyStride + tileId; }
uint wayBitsAt(uint bodyId) { return 7u * params.bodyStride + bodyId; }
uint tileClampedAt(uint tileId) { return 8u * params.bodyStride + tileId; }

// --- Deterministic math wrappers (all route through det_math.slang!) ---

struct Xf
{
    float4 q;
    float3 p;
};
struct Sym3
{
    float xx, xy, xz, yy, yz, zz;
};

float3 mulSym(Sym3 m, float3 a)
{
    return float3(m.xx * a.x + (m.xy * a.y + m.xz * a.z), m.xy * a.x + (m.yy * a.y + m.yz * a.z),
                  m.xz * a.x + (m.yz * a.y + m.zz * a.z));
}
Sym3 inertiaOf(Mass m)
{
    return { m.ixx, m.ixy, m.ixz, m.iyy, m.iyz, m.izz };
}
Sym3 addSym(Sym3 a, Sym3 b)
{
    return { a.xx + b.xx, a.xy + b.xy, a.xz + b.xz, a.yy + b.yy, a.yz + b.yz, a.zz + b.zz };
}
Sym3 invertSym(Sym3 m)
{
    float xx = m.yy * m.zz - m.yz * m.yz;
    float xy = m.xz * m.yz - m.xy * m.zz;
    float xz = m.xy * m.yz - m.xz * m.yy;
    float yy = m.xx * m.zz - m.xz * m.xz;
    float yz = m.xy * m.xz - m.xx * m.yz;
    float zz = m.xx * m.yy - m.xy * m.xy;
    float det = m.xx * xx + (m.xy * xy + m.xz * xz);
    float inv = abs(det) > TINY ? detRcp(det) : 0.0;
    return { inv * xx, inv * xy, inv * xz, inv * yy, inv * yz, inv * zz };
}

float3 rotate(float4 q, float3 v)
{
    float3 t = detCross(q.xyz, v) + q.w * v;
    return v + 2.0 * detCross(q.xyz, t);
}
float3 invRotate(float4 q, float3 v)
{
    float3 t = detCross(q.xyz, v) - q.w * v;
    return v + 2.0 * detCross(q.xyz, t);
}
float4 mulQuat(float4 a, float4 b)
{
    return float4(detCross(a.xyz, b.xyz) + a.w * b.xyz + b.w * a.xyz, a.w * b.w - detDot(a.xyz, b.xyz));
}
float4 invMulQuat(float4 a, float4 b)
{
    return float4(detCross(b.xyz, a.xyz) + a.w * b.xyz - b.w * a.xyz, a.w * b.w + detDot(a.xyz, b.xyz));
}
float4 normalizeQuat(float4 q)
{
    return detNormalizeQuat(q);
}
Xf invMul(Xf a, Xf b)
{
    return { invMulQuat(a.q, b.q), invRotate(a.q, b.p - a.p) };
}
Xf invert(Xf a)
{
    float4 q = float4(-a.q.xyz, a.q.w);
    return { q, invRotate(a.q, -a.p) };
}
float3 transform(Xf x, float3 p)
{
    return rotate(x.q, p) + x.p;
}
float3 invTransform(Xf x, float3 p)
{
    return invRotate(x.q, p - x.p);
}

uint2 packHalves(float4 a) { return detPackHalves(a); }
float4 unpackHalves(uint2 a) { return detUnpackHalves(a); }
uint3 packPair(float3 a, float3 b) { return detPackPair(a, b); }
void unpackPair(uint3 v, out float3 a, out float3 b) { detUnpackPair(v, a, b); }
uint packNormal(float3 n) { return detPackNormal(n); }
float3 unpackNormal(uint v) { return detUnpackNormal(v); }

void packInertia(inout State s, float invMass, Sym3 m)
{
    float scale = invMass > 0.0 ? detRcp(invMass) : 1.0;
    s.invMass = invMass;
    uint2 a = detPackHalves(clamp(scale * float4(m.xx, m.xy, m.xz, m.yy), -65504.0, 65504.0));
    s.i0 = a.x;
    s.i1 = a.y;
    s.i2 = detPackHalves(clamp(scale * float4(m.yz, m.zz, 0.0, 0.0), -65504.0, 65504.0)).x;
}
Sym3 inertiaOf(State s)
{
    float scale = s.invMass > 0.0 ? s.invMass : 1.0;
    float4 a = scale * detUnpackHalves(uint2(s.i0, s.i1));
    float2 b = scale * detUnpackHalves(uint2(s.i2, 0u)).xy;
    return { a.x, a.y, a.z, a.w, b.x, b.y };
}
float4 turnOf(State s)
{
    return float4(s.dq, detSqrt(max(0.0, 1.0 - detDot(s.dq, s.dq))));
}

float3 safeNormalize(float3 a) { return detSafeNormalize(a); }
float3 perp(float3 a)
{
    return detSafeNormalize(a.x < -0.5 || 0.5 < a.x ? float3(a.y, -a.x, 0.0) : float3(0.0, a.z, -a.y));
}
float3 modifiedCross(float3 a, float3 b)
{
    return float3(a.y * b.z + a.z * b.y, a.z * b.x + a.x * b.z, a.x * b.y + a.y * b.x);
}
void turnInertia(inout Mass mass, BodyProps props, float4 q)
{
    float3 r0 = rotate(q, float3(1.0, 0.0, 0.0));
    float3 r1 = rotate(q, float3(0.0, 1.0, 0.0));
    float3 r2 = rotate(q, float3(0.0, 0.0, 1.0));
    float3 a = r0 * props.vxx + r1 * props.vxy + r2 * props.vxz;
    float3 b = r0 * props.vxy + r1 * props.vyy + r2 * props.vyz;
    float3 c = r0 * props.vxz + r1 * props.vyz + r2 * props.vzz;
    mass.ixx = a.x * r0.x + b.x * r1.x + c.x * r2.x;
    mass.ixy = a.x * r0.y + b.x * r1.y + c.x * r2.y;
    mass.ixz = a.x * r0.z + b.x * r1.z + c.x * r2.z;
    mass.iyy = a.y * r0.y + b.y * r1.y + c.y * r2.y;
    mass.iyz = a.y * r0.z + b.y * r1.z + c.y * r2.z;
    mass.izz = a.z * r0.z + b.z * r1.z + c.z * r2.z;
}

float speculativeDistance()
{
    return 4.0 * params.linearSlop;
}

void boundsOf(ShapeGeom shape, float4 q, float3 p, out float3 lower, out float3 upper)
{
    if (shape.type == SHAPE_BOX)
    {
        float4 wq = mulQuat(q, shape.q);
        float3 middle = p + rotate(q, shape.boxCenter);
        float3 h = shape.halfExtents;
        float3 reach = abs(rotate(wq, float3(h.x, 0.0, 0.0))) +
                       abs(rotate(wq, float3(0.0, h.y, 0.0))) +
                       abs(rotate(wq, float3(0.0, 0.0, h.z)));
        lower = middle - reach;
        upper = middle + reach;
    }
    else if (shape.type == SHAPE_HULL)
    {
        float3 middle = p + rotate(q, 0.5 * (shape.c1 + shape.c2));
        float3 h = 0.5 * (shape.c2 - shape.c1);
        float3 reach = abs(rotate(q, float3(h.x, 0.0, 0.0))) +
                       abs(rotate(q, float3(0.0, h.y, 0.0))) +
                       abs(rotate(q, float3(0.0, 0.0, h.z)));
        lower = middle - reach;
        upper = middle + reach;
    }
    else
    {
        float3 a = p + rotate(q, shape.c1);
        float3 b = p + rotate(q, shape.c2);
        lower = min(a, b) - shape.radius;
        upper = max(a, b) + shape.radius;
    }
}

void tightBoundsOf(ShapeGeom shape, Body body, out float3 lower, out float3 upper)
{
    boundsOf(shape, body.q, body.p, lower, upper);
    float pad = 0.5 * speculativeDistance() + 1.0e-4;
    lower -= pad;
    upper += pad;
}

bool filtersMatch(ShapeMat a, ShapeMat b)
{
    if (a.group == b.group && a.group != 0)
        return a.group > 0;
    return any((a.mask & b.category) != 0u) && any((a.category & b.mask) != 0u);
}

int3 cellOfPoint(float3 p, float invCellSize)
{
    return int3(floor(p * invCellSize));
}

uint packCellTag(int3 c)
{
    return (uint(c.x) & 0x3FFu) | ((uint(c.y) & 0x3FFu) << 10u) | ((uint(c.z) & 0x3FFu) << 20u);
}

uint shapeRankOf(uint type)
{
    return type == SHAPE_HULL ? 3u : type == SHAPE_BOX ? 2u : type == SHAPE_CAPSULE ? 1u : 0u;
}

uint hashCellMask(int3 c, uint mask)
{
    uint h = uint(c.y) * 19349663u ^ uint(c.z) * 83492791u;
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    return ((h ^ (h >> 15)) + uint(c.x)) & mask;
}

uint hashPairKey(uint lo, uint hi)
{
    uint h = lo * 0x9E3779B1u ^ (hi * 0x85EBCA77u);
    h ^= h >> 15;
    h *= 0xC2B2AE3Du;
    return h ^ (h >> 13);
}

void writeDispatchArgs(RWStructuredBuffer<uint> args, uint at, uint groups)
{
    args[4u * at + 0u] = groups;
    args[4u * at + 1u] = 1u;
    args[4u * at + 2u] = 1u;
    args[4u * at + 3u] = 0u;
}

void addBoundaryDelta(uint sortedIdx, float3 dv, float3 dw)
{
    int3 qv = toFixed32(dv);
    int3 qw = toFixed32(dw);
#ifdef FALCON_WGSL
    for (uint k = 0u; k < 3u; ++k)
    {
        InterlockedAdd(boundaryDeltaWords[8u * sortedIdx + k], asuint(qv[k]));
        InterlockedAdd(boundaryDeltaWords[8u * sortedIdx + 4u + k], asuint(qw[k]));
    }
#else
    InterlockedAdd(boundaryDelta[sortedIdx].dvx, qv.x);
    InterlockedAdd(boundaryDelta[sortedIdx].dvy, qv.y);
    InterlockedAdd(boundaryDelta[sortedIdx].dvz, qv.z);
    InterlockedAdd(boundaryDelta[sortedIdx].dwx, qw.x);
    InterlockedAdd(boundaryDelta[sortedIdx].dwy, qw.y);
    InterlockedAdd(boundaryDelta[sortedIdx].dwz, qw.z);
#endif
}
