// Box3D on the GPU: what the CPU and the shaders share (gpu_world.c has the same structs), and
// Box3D's math as it is on the CPU. Matrices are symmetric ones of six numbers.
#pragma once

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
// (ours. An asleep body is as good as static, but touching it wakes it.)
static const uint BODY_STATIC = 1u << 31;
static const uint BODY_ASLEEP = 1u << 30;
static const uint BODY_ASLEEP_DYNAMIC = 1u << 29;
static const uint BODY_AWAKE = 1u << 28;
static const uint BODY_ON_CPU = 1u << 27;  // the CPU finishes its steps: it has a shape that only the CPU knows
static const uint BODY_HANDED_OVER = 1u << 26;  // the CPU finishes this one
static const uint BODY_FROZEN = 1u << 25;       // instead of BODY_DYNAMIC: as good as static for now (freeze_bodies.slang)

static const uint SHAPE_CAPSULE = 0;
static const uint SHAPE_HULL = 3;
static const uint SHAPE_SPHERE = 5;

static const uint SHAPE_CAN_RECYCLE = 1;
static const uint SHAPE_HIT_EVENTS = 2;
static const uint SHAPE_LARGE_FACES = 4;  // a hull with a face of more than 8 corners
static const uint SHAPE_NO_PAIRS = 8;     // a sensor, or of a type that is the CPU's
static const uint SHAPE_BOUNDED = 16;     // its box is kept here

static const uint CONTACT_RECYCLE = 1;
static const uint CONTACT_HIT_EVENTS = 2;
static const uint CONTACT_ALIVE = 4;
static const uint CONTACT_QUEUE_SHIFT = 8;  // which narrow phase it goes to (LIST_*)

static const uint STATE_VALID = 1;     // the cached pose is good
static const uint STATE_TOUCHING = 2;
static const uint STATE_RECYCLED = 4;  // the manifold of an earlier step: its separations are due

// (its color and 1, or 0 for none: it stays from step to step)
static const uint STATE_COLOR_SHIFT = 8;
static const uint STATE_COLOR = 63u << STATE_COLOR_SHIFT;
static const uint STATE_WITHIN = 1u << 14;  // a color of those within a region: they have their own (see below)

static const uint OVERFLOW_COLOR = 31;  // whose contacts do share bodies: solved one after the other
static const uint COLOR_COUNT = 32;

// (all by body id)
struct Body
{
    float4 q;
    float3 p;
    uint flags;
    float3 center;
    float sleepTime;  // how long it has rested
    float3 maxExtent;  // 0: static
    float pad1;
};

// A body as the solver has it: all of it in one cache line (memory traffic is what limits the solver).
struct State
{
    float3 v;
    float invMass;
    float3 w;
    uint i0;    // the inverse inertia, in half floats, of a mass of 1: xx, xy
    float3 dp;
    uint i1;    // xz, yy
    float3 dq;  // (its w is what makes it a unit quaternion, never negative)
    uint i2;    // yz, zz
};

// A body after the step, for the CPU (b3GpuPose), by body id.
struct BodyResult
{
    float4 q;
    float3 p;
    uint step;
    float3 v;
    float sleepTime;
    float3 w;
    uint flags;
};
// One whose step the CPU finishes: b3BodyState, as its own solver leaves it.
struct FastBody
{
    float3 v;
    float pad0;
    float3 w;
    float pad1;
    float3 dp;
    uint flags;
    float4 dq;
    uint id;
    uint pad2[3];
};

// A body's velocities in a substep before its contacts do anything (floats). Before the first one: what the impulses
// of the step before do to them (whole numbers: see addWarmStart).
struct Unpushed
{
    int3 v;
    int pad0;
    int3 w;
    int pad1;
};

// (in the world)
struct Mass
{
    float invMass;
    float ixx, ixy, ixz, iyy, iyz, izz;
    uint flags;
};

// What rarely changes of a body: sent when it does.
struct BodyProps
{
    float3 localCenter;
    float invMass;
    float3 maxExtent;
    float linearDamping;
    float vxx, vxy, vxz, vyy, vyz, vzz;  // local inverse inertia
    float angularDamping;
    float gravityScale;
    float ixx, ixy, ixz, iyy, iyz, izz;  // local inertia (gyroscopic torque)
    float sleepSpeed;  // slower than this it rests. Negative: it never sleeps
    float fastMotion;  // moving further than this in a step it may pass through something
    float3 force;      // (of one step)
    uint id;
    float3 torque;
    float pad2;
    // (the GPU's own: where it has stayed about, and for how long. See freeze_bodies.slang)
    float4 stillQ;
    float3 stillCenter;
    float stillTime;
};

// (sent when the CPU has changed it)
struct BodyPose
{
    float4 q;
    float3 center;
    uint id;
    float3 v;
    uint flags;
    float3 w;
    float sleepTime;
};

// (c1 and c2 of a hull are its box)
struct Shape
{
    float3 c1;
    float radius;
    float3 c2;
    uint type;
    uint hull;  // where its hull starts in hullData
    uint id;    // (of an upload)
    uint body;
    uint flags;  // SHAPE_*
    float friction, restitution, rollingResistance;
    float rollingRadius;
    float3 tangentVelocity;
    int group;
    uint2 category;
    uint2 mask;
    uint born;     // the step it came with: contacts of before are of another shape that had its id
    uint changed;  // the step its material last changed
    float margin;      // how much fatter its box is made
    float fastMotion;  // moving further than this in a step it may pass through something
};

// (Three numbers in a row that don't start at a multiple of 16 bytes are three single ones, here and below: in SPIR-V and
// WGSL a float3 would be put further on.)
struct TreeNode  // (b3TreeNode)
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

// (fat ones: they change only when a shape leaves its own)
struct Aabb
{
    float3 lower;
    uint id;  // (of an upload, or in the grid)
    float3 upper;
    uint moved;  // the step it changed
};

struct Contact
{
    uint shapeA, shapeB;
    uint bodyA, bodyB;
    float friction, restitution, rollingResistance;
    uint flags;               // CONTACT_*
    float3 tangentVelocityA;  // local to the bodies
    uint manifold;            // (of an upload: where its manifold is)
    float3 tangentVelocityB;
    uint state;  // (of an upload: STATE_TOUCHING and the color)
};

struct ContactState
{
    float4 cachedRotationA;
    float4 cachedRotationB;
    float4 cachedRelativeQ;
    float3 cachedRelativeP;
    uint flags;
    float cacheSeparation;
    uint cacheType;
    uint cacheFeatures;  // (A's, and B's in the high half)
    float gap;           // when they don't touch: at least so far apart, at the cached pose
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
    float3 normal;
    float twistImpulse;
    float3 frictionImpulse;
    uint pointCount;
    float3 rollingImpulse;
    uint pad0;
    float4 normalImpulse;  // (of the points)
    float4 totalNormalImpulse;
    float4 normalVelocity;
    float3 offset;  // from a point's anchor on A to that on B
    uint pad1;
    ManifoldPoint points[4];
};

// (a contact the CPU found: a mesh's, a height field's or a compound's)
struct CpuContact
{
    uint bodyA, bodyB;
    uint manifoldStart, manifoldCount;
    float friction, restitution, rollingResistance;
    uint color;
    float3 tangentVelocity;
    uint pad;
};
struct CpuImpulse
{
    float3 friction;
    float twist;
    float3 rolling;
    float pad;
    float4 normal;
    float4 totalNormal;
    float4 normalVelocity;
};

struct Hit
{
    uint shapeA, shapeB;
    float speed;
    uint bodyA;
    float3 point;
    uint bodyB;
    float3 normal;
    float pad;
};

// A contact whose surfaces pass each other, or roll.
struct Motion
{
    uint shapeA, shapeB;
    float slip;
    float impulse;
    float3 position;
    float pad0;
    float3 normal;
    float pad1;
};

// A contact and its manifold, on its way back to the CPU for good.
struct KeptContact
{
    uint shapeA, shapeB;
    uint state;
    uint pad;
    Manifold manifold;
};

// A manifold's constraint is in three parts, as small as can be: all contacts of a big world go through the memory
// many times a step. This one every sweep reads, none writes. Mostly half floats: masses are in units of the two
// bodies' (massUnit), and there is one anchor a point, on the lighter body (a chip under a slab needs
// it exact, the slab doesn't). The other's is `offset` away.
struct Constraint
{
    uint bodyA, bodyB;
    uint info;    // the points, CONSTRAINT_* and how many more manifolds of the same contact follow
    uint normal;  // (see packNormal)
    uint anchorWords[6];
    uint3 anchors(uint pair)  // (two points in each)
    {
        return uint3(anchorWords[3 * pair], anchorWords[3 * pair + 1], anchorWords[3 * pair + 2]);
    }
    [mutating] void setAnchors(uint pair, uint3 value)
    {
        for (uint i = 0; i < 3; ++i)
            anchorWords[3 * pair + i] = value[i];
    }
    uint2 separation;
    uint2 normalMass;
    uint2 offset;
};
static const uint CONSTRAINT_POINTS = 7;
static const uint CONSTRAINT_STATIC = 8;  // one of its bodies is static: stiffer
static const uint CONSTRAINT_DYNAMIC_A = 16;
static const uint CONSTRAINT_DYNAMIC_B = 32;
static const uint CONSTRAINT_BOUNCY = 64;    // its surfaces have restitution
static const uint CONSTRAINT_ANCHOR_B = 128;  // the anchors are those on B
static const uint CONSTRAINT_MORE_SHIFT = 8;

// This one is for friction and rolling (and restitution).
struct FrictionConstraint
{
    uint2 center;           // the middle of the anchors, and the friction
    uint tangentVelocity;
    uint materials;         // restitution, rolling resistance
    uint2 mass;             // the tangents': xx, xy, yy, and the twist's
    uint2 relativeVelocity;  // of each point, before the step
};

// And the impulses.
struct Impulses
{
    float4 normal;
    float4 totalNormal;
    float2 friction;
    float twist;
    uint restitution0;  // (four half floats)
    float3 rolling;
    uint restitution1;
};

// (constants of a step)
struct StepParams
{
    float h, invH;
    float contactSpeed;
    float restitutionThreshold;
    // softness: bias rate (times the mass scale), mass scale, impulse scale
    float dynamicBias, dynamicMass, dynamicImpulse;
    float maxLinearSpeed;
    float staticBias, staticMass, staticImpulse;
    float maxAngularSpeed;
    float3 gravity;
    float linearSlop;
    float recycleDistance;
    float hitThreshold;
    float warmStart;
    uint propagateRestitution;
    uint listStride;
    uint cpuContactCount;   // the contacts the CPU found: their constraints come first
    uint cpuManifoldCount;  // (and their manifolds')
    uint cpuOverflowStart, cpuOverflowCount;
    uint step;
    uint findAll;  // every shape looks for contacts, not only those that moved
    float cellSize;
    uint gridMask;
    uint pairMask;
    uint contactCapacity;
    uint bodyStride;
    uint colorLimit;
    float motionSpeed;
    float dt;
    uint rules;  // RULE_*
    uint regionCount;
    uint regionColorLimit;
    uint solveRegions;  // 0: only the order is of use
    uint pad;
};
static const uint RULE_SLEEP = 1;
static const uint RULE_CONTINUOUS = 2;
static const uint RULE_FREEZE = 4;
static const float TIME_TO_FREEZE = 0.5;  // that a body has to stay within STILL_WAY (m)
static const float STILL_WAY = 0.012;
static const float LOOSE_TIME = TIME_TO_FREEZE - 0.1;  // (what it is set to when one thaws: some steps in which it may fall)
// (by body, once the shapes that look for contacts have: how it moves itself, what does near it, and then whether it
// is frozen, was until now, or lies still in any way. A word a body: what goes over all contacts reads only that.)
static const uint LIST_UNREST = 4;
static const uint IS_MOVING = 1, IS_FAST = 2, NEAR_MOVING = 4, NEAR_FAST = 8;
static const uint IS_FROZEN = 16, THAWED = 32, IS_STILL = 64;
static const uint MOST_HITS = 4096;
static const uint MOST_MOTIONS = 1024;
static const uint MOST_WAKES = 1024;

struct Push
{
    uint count, start, a, b;
};

#ifdef FALCON_PORTABLE  // (falcon_shaderc --kernels: neither WebGPU nor SDL_GPU has push constants)
[[vk::binding(1, 1)]] ConstantBuffer<Push> push : register(b0);
#else
[[vk::push_constant]] ConstantBuffer<Push> push : register(b0);
#endif
[[vk::binding(0, 1)]] ConstantBuffer<StepParams> params : register(b1);

[[vk::binding(0, 0)]] RWStructuredBuffer<Body> bodies : register(u0);
[[vk::binding(1, 0)]] RWStructuredBuffer<State> states : register(u1);
[[vk::binding(2, 0)]] RWStructuredBuffer<Mass> masses : register(u2);
[[vk::binding(3, 0)]] RWStructuredBuffer<BodyProps> bodyProps : register(u3);
[[vk::binding(4, 0)]] RWStructuredBuffer<Shape> shapes : register(u4);
[[vk::binding(5, 0)]] RWStructuredBuffer<Aabb> aabbs : register(u5);
[[vk::binding(6, 0)]] RWStructuredBuffer<Contact> contacts : register(u6);
[[vk::binding(7, 0)]] RWStructuredBuffer<ContactState> contactStates : register(u7);
[[vk::binding(8, 0)]] RWStructuredBuffer<Manifold> manifolds : register(u8);
[[vk::binding(9, 0)]] RWStructuredBuffer<Constraint> constraints : register(u9);
[[vk::binding(10, 0)]] RWStructuredBuffer<FrictionConstraint> frictionConstraints : register(u10);
[[vk::binding(11, 0)]] RWStructuredBuffer<uint> lists : register(u11);
[[vk::binding(12, 0)]] RWStructuredBuffer<uint> counters : register(u12);
// (u13 is the awake bodies or the indirect dispatches, u14 and u15 what the CPU reads: it depends on the pass)
[[vk::binding(21, 0)]] RWStructuredBuffer<uint> pool : register(u16);
[[vk::binding(22, 0)]] RWStructuredBuffer<uint> grid : register(u17);
[[vk::binding(23, 0)]] RWStructuredBuffer<uint> pairTable : register(u18);
[[vk::binding(24, 0)]] RWStructuredBuffer<uint> bodyColors : register(u19);
[[vk::binding(25, 0)]] RWStructuredBuffer<uint> claims : register(u20);
[[vk::binding(26, 0)]] RWStructuredBuffer<uint> colorContacts : register(u21);
// (once contacts have their colors, in the claims' place)
[[vk::binding(25, 0)]] RWStructuredBuffer<State> solverStates : register(u20);
[[vk::binding(27, 0)]] RWStructuredBuffer<Unpushed> unpushed : register(u22);
#ifdef FALCON_WGSL
[[vk::binding(27, 0)]] RWStructuredBuffer<uint> unpushedWords : register(u22);  // (its atomics are on plain words)
#define EXCHANGE_IF(buffer, index, expected, value, was) buffer.fxExchangeIf(index, expected, value, was)
#else
#define EXCHANGE_IF(buffer, index, expected, value, was) InterlockedCompareExchange(buffer[index], expected, value, was)
#endif
[[vk::binding(28, 0)]] RWStructuredBuffer<Impulses> impulses : register(u23);

// (hulls: see gpu_world.c's packHull)
[[vk::binding(16, 0)]] StructuredBuffer<uint4> hullData : register(t0);
// (what the CPU sent: which type depends on the pass, t1 to t3)

// Which contacts there are: slots of `contacts`, `contactStates` and `manifolds`, each alive or free. A
// contact keeps its slot for as long as its shapes' boxes overlap.
static const uint POOL_HIGH = 0;       // the slots ever used
static const uint POOL_FREE = 1;       // how many of them are free
static const uint POOL_ALLOCATED = 2;  // taken in this step so far (settlePool makes it count)
static const uint POOL_SLOTS = 8;      // the free ones, from here on

// Lists (params.listStride apart), and their lengths among the counters.
static const uint LIST_ROUND = 0;       // contacts by narrow phase: spheres and capsules
static const uint LIST_HULL_ROUND = 1;  // a hull and a sphere or a capsule
static const uint LIST_HULLS = 2;
static const uint LIST_LARGE_HULLS = 3;
static const uint NARROW_PHASE_COUNT = 4;
static const uint LIST_MOVED = 4;      // shapes that look for contacts
static const uint LIST_LARGE = 5;      // shapes too large for the grid
static const uint LIST_UNCOLORED = 6;  // touching contacts without a color yet
static const uint LIST_PROPOSED = 7;   // (the colors they would like)
static const uint LIST_TOUCHING = 8;   // (how many: COUNTER_TOUCHING)
// (and once they have: which stretch of a region each contact is in, and its place there)
static const uint LIST_STRETCH = 6;
static const uint LIST_IN_STRETCH = 7;
// (before there are any, by shape: its cell in the grid, and its place there)
static const uint LIST_CELL = 6;
static const uint LIST_IN_CELL = 7;
// (after the narrow phase: sort_regions.slang's keys and bodies, twice)
static const uint LIST_SORT_KEYS = 0;
static const uint LIST_SORT_IDS = 1;
// (and when the step is solved. Their dispatches are at the same numbers)
static const uint LIST_FAST_BODIES = 0;
static const uint LIST_FAST_SHAPES = 1;

static const uint COUNTER_HITS = 8;
static const uint COUNTER_RESTITUTION = 9;
static const uint COUNTER_MOTIONS = 10;
static const uint COUNTER_WAKES = 11;
static const uint COUNTER_DROPPED = 12;  // contacts there was no room for
static const uint COUNTER_KEPT = 13;
static const uint COUNTER_SOLVED = 14;
static const uint COUNTER_POOL_HIGH = 15;
static const uint COUNTER_POOL_FREE = 16;
static const uint COUNTER_ADDED = 17;
static const uint COUNTER_GRID = 18;  // shapes in the grid
static const uint COUNTER_RESTING = 19;  // bodies long enough at rest to sleep
static const uint COUNTER_MOVING = 20;   // and the others that may
static const uint COUNTER_FAST = 21;     // bodies whose step the CPU finishes
static const uint COUNTER_RESTFUL = 22;  // bodies of islands in which all rest (see find_islands.slang)
static const uint COUNTER_BETWEEN = 23;  // contacts between regions, whose constraints are after those within
static const uint COUNTER_TOUCHING = 24;
static const uint COUNTER_FAST_BODIES = 25;  // those that sweep_bodies.slang looks at, and their shapes
static const uint COUNTER_FAST_SHAPES = 26;
static const uint COUNTER_SWEPT = 27;        // and those that would have passed through something
static const uint COUNTER_FROZEN = 28;       // bodies (see freeze_bodies.slang)
static const uint COUNTER_COLOR_SIZE = 32;     // of each color
static const uint COUNTER_COLOR_START = 64;    // where its contacts start in colorContacts
static const uint COUNTER_COLOR_CURSOR = 96;
static const uint COUNTER_SIZES = 128;         // shapes in the grid by size (see gpu_world.c's bucketOf)
static const uint COUNTER_BETWEEN_SIZE = 384;  // of each color, those between regions
static const uint COUNTER_COUNT = 448;

// Indirect dispatches: the lists' (by number), then these.
static const uint ARGS_POOL = 8;
static const uint ARGS_SOLVED = 9;
static const uint ARGS_TOUCHING = 10;
static const uint ARGS_COLORS = 11;

// --- regions ---

// Moving bodies near each other, by REGION_SIZE. Which body is where changes now and then: sort_regions.slang.
// It is in bodyColors, after the masks: each body's place. The solver has its bodies in that order,
// and each color's contacts too: what is fetched from the memory together is of use together. And a group of threads
// may take a region into its own memory and solve there what is between its bodies (solve_regions.slang).
static const uint REGION_SIZE = 128;
static const uint NO_REGION = ~0u;

// A frozen body that lost something it touched may fall: it gets some steps to do so.
void loosen(uint body)
{
    if ((bodies[body].flags & BODY_FROZEN) != 0)
        bodyProps[body].stillTime = LOOSE_TIME;
}

uint placeOf(uint body)
{
    return params.regionCount > 0 ? bodyColors[3 * params.bodyStride + body] : NO_REGION;
}
// Where a body is in solverStates (and unpushed): those without a place come after all that have one.
uint solverOf(uint body)
{
    uint place = placeOf(body);
    return place != NO_REGION ? place : params.regionCount * REGION_SIZE + body;
}
// The region whose contact it is, or none: what is between two of them. (What isn't dynamic is of any region.)
uint regionBetween(uint bodyA, uint bodyB)
{
    if (params.solveRegions == 0)
        return NO_REGION;
    uint a = placeOf(bodyA), b = placeOf(bodyB);
    bool dynamicA = (masses[bodyA].flags & BODY_DYNAMIC) != 0, dynamicB = (masses[bodyB].flags & BODY_DYNAMIC) != 0;
    if ((dynamicA && a == NO_REGION) || (dynamicB && b == NO_REGION) || !(dynamicA || dynamicB))
        return NO_REGION;
    a /= REGION_SIZE;
    b /= REGION_SIZE;
    return dynamicA && dynamicB && a != b ? NO_REGION : dynamicA ? a : b;
}

// A stretch: contacts of one color, within one region, or between regions and one of its bodies in this one. Where
// each starts is in the grid's buffer. (counted, then added up as the grid's cells are)
uint stretchWithin(uint region, uint color)
{
    return region * COLOR_COUNT + color;
}
uint stretchBetween(uint color, uint region)
{
    return params.regionCount * COLOR_COUNT + color * max(params.regionCount, 1) + region;
}
uint stretchStart(uint stretch)
{
    uint blocks = (2 * COLOR_COUNT * max(params.regionCount, 1) + 256) & ~255u, tops = blocks + (blocks >> 8);
    return grid[stretch] + grid[blocks + (stretch >> 8)] + grid[tops + (stretch >> 16)];
}

// --- math ---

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
    float inv = abs(det) > TINY ? 1.0 / det : 0.0;
    return { inv * xx, inv * xy, inv * xz, inv * yy, inv * yz, inv * zz };
}

float3 rotate(float4 q, float3 v)
{
    float3 t = cross(q.xyz, v) + q.w * v;
    return v + 2.0 * cross(q.xyz, t);
}
float3 invRotate(float4 q, float3 v)
{
    float3 t = cross(q.xyz, v) - q.w * v;
    return v + 2.0 * cross(q.xyz, t);
}
float4 mulQuat(float4 a, float4 b)
{
    return float4(cross(a.xyz, b.xyz) + a.w * b.xyz + b.w * a.xyz, a.w * b.w - dot(a.xyz, b.xyz));
}
float4 invMulQuat(float4 a, float4 b)
{
    return float4(cross(b.xyz, a.xyz) + a.w * b.xyz - b.w * a.xyz, a.w * b.w + dot(a.xyz, b.xyz));
}
float4 normalizeQuat(float4 q)
{
    float l = dot(q, q);
    return l > TINY ? q * (1.0 / sqrt(l)) : float4(0, 0, 0, 1);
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

uint2 packHalves(float4 a)
{
    uint4 h = f32tof16(a);
    return h.xz | (h.yw << 16);
}
float4 unpackHalves(uint2 a)
{
    return f16tof32(uint4(a.x & 0xFFFF, a.x >> 16, a.y & 0xFFFF, a.y >> 16));
}
uint3 packPair(float3 a, float3 b)
{
    uint3 x = f32tof16(clamp(a, -65504, 65504)), y = f32tof16(clamp(b, -65504, 65504));
    return uint3(x.x | (x.y << 16), x.z | (y.z << 16), y.x | (y.y << 16));
}
void unpackPair(uint3 v, out float3 a, out float3 b)
{
    uint3 low = v & 0xFFFF, high = v >> 16;
    a = f16tof32(uint3(low.x, high.x, low.y));
    b = f16tof32(uint3(low.z, high.z, high.y));
}

// (on the faces of an octahedron, laid out flat: 16 bits each way)
uint packNormal(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 p = n.z >= 0 ? n.xy : (1 - abs(n.yx)) * float2(n.x >= 0 ? 1 : -1, n.y >= 0 ? 1 : -1);
    uint2 q = uint2(int2(round(clamp(p, -1, 1) * 32767)) + 32767);
    return q.x | (q.y << 16);
}
float3 unpackNormal(uint v)
{
    float2 p = (float2(v & 0xFFFF, v >> 16) - 32767) / 32767;
    float3 n = float3(p, 1 - abs(p.x) - abs(p.y));
    float back = max(-n.z, 0);
    n.x += n.x >= 0 ? -back : back;
    n.y += n.y >= 0 ? -back : back;
    return normalize(n);
}

// (a body without mass but with inertia has it as it is)
void packInertia(inout State s, float invMass, Sym3 m)
{
    float scale = invMass > 0 ? 1 / invMass : 1;
    s.invMass = invMass;
    uint2 a = packHalves(clamp(scale * float4(m.xx, m.xy, m.xz, m.yy), -65504, 65504));
    s.i0 = a.x;
    s.i1 = a.y;
    s.i2 = packHalves(clamp(scale * float4(m.yz, m.zz, 0, 0), -65504, 65504)).x;
}
Sym3 inertiaOf(State s)
{
    float scale = s.invMass > 0 ? s.invMass : 1;
    float4 a = scale * unpackHalves(uint2(s.i0, s.i1));
    float2 b = scale * unpackHalves(uint2(s.i2, 0)).xy;
    return { a.x, a.y, a.z, a.w, b.x, b.y };
}
float4 turnOf(State s)
{
    return float4(s.dq, sqrt(max(0, 1 - dot(s.dq, s.dq))));
}

float3 safeNormalize(float3 a)
{
    float l = dot(a, a);
    return l > TINY ? a * (1.0 / sqrt(l)) : float3(0, 0, 0);
}
float3 perp(float3 a)
{
    return safeNormalize(a.x < -0.5 || 0.5 < a.x ? float3(a.y, -a.x, 0) : float3(0, a.z, -a.y));
}
float3 modifiedCross(float3 a, float3 b)
{
    return float3(a.y * b.z + a.z * b.y, a.z * b.x + a.x * b.z, a.x * b.y + a.y * b.x);
}
// A body's inverse inertia in the world: R * I * transpose(R).
void turnInertia(inout Mass mass, BodyProps props, float4 q)
{
    float3 r0 = rotate(q, float3(1, 0, 0));
    float3 r1 = rotate(q, float3(0, 1, 0));
    float3 r2 = rotate(q, float3(0, 0, 1));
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
void noteTouching(uint contact)
{
    uint slot;
    InterlockedAdd(counters[COUNTER_TOUCHING], 1, slot);
    lists[LIST_TOUCHING * params.listStride + slot] = contact;
}
float speculativeDistance()
{
    return 4.0 * params.linearSlop;
}

// (as b3ShouldShapesCollide)
bool filtersMatch(Shape a, Shape b)
{
    if (a.group == b.group && a.group != 0)
        return a.group > 0;
    return any((a.mask & b.category) != 0) && any((a.category & b.mask) != 0);
}
