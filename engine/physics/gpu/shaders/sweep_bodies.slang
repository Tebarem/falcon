// Continuous collision: bodies that moved so far in a step that they may have passed through something static are
// moved along their way again, and stop where they first touch it (b3SolveContinuous and b3TimeOfImpact on the
// CPU). Each of their shapes looks for itself: how far it gets. A body with a mesh or a height field in its way is
// the CPU's: only that knows those.
#include "finished_bodies.slang"
#include "hulls.slang"

[[vk::binding(17, 0)]] StructuredBuffer<TreeNode> staticNodes : register(t1);
[[vk::binding(13, 0)]] RWStructuredBuffer<uint> dispatchArgs : register(u13);

[shader("compute")]
[numthreads(1, 1, 1)]
void writeSweepArgs()
{
    uint counts[2] = { counters[COUNTER_FAST_BODIES], counters[COUNTER_FAST_SHAPES] };
    for (uint i = 0; i < 2; ++i)
    {
        dispatchArgs[4 * i] = (counts[i] + 63) / 64;
        dispatchArgs[4 * i + 1] = 1;
        dispatchArgs[4 * i + 2] = 1;
        dispatchArgs[4 * i + 3] = 0;
    }
}

// --- a way ---

struct Sweep
{
    float3 c1;
    float4 q1;
    float3 c2;
    float4 q2;
    float3 localCenter;
};

float4 turnAt(Sweep s, float t)
{
    return normalizeQuat(lerp(dot(s.q1, s.q2) < 0 ? -s.q1 : s.q1, s.q2, t));
}
Xf poseAt(Sweep s, float t)
{
    Xf x;
    x.q = turnAt(s, t);
    x.p = lerp(s.c1, s.c2, t) - rotate(x.q, s.localCenter);
    return x;
}

// From what the solver still has of the body.
Sweep wayOfBody(uint id, Body body)
{
    State s = solverStates[solverOf(id)];
    float4 dq = turnOf(s);
    Sweep w;
    w.c2 = body.center;
    w.q2 = body.q;
    w.c1 = body.center - s.dp;
    w.q1 = normalizeQuat(mulQuat(float4(-dq.xyz, dq.w), body.q));
    w.localCenter = bodyProps[id].localCenter;
    return w;
}

// --- distance ---

// (a hull's corners, or the one or two of a round shape)
struct Points
{
    Hull hull;
    float3 c1, c2;
    uint count;
    float radius;
};

Points pointsOf(Shape s)
{
    Points p = (Points)0;
    if (s.type == SHAPE_HULL)
    {
        p.hull = loadHull(s.hull);
        p.count = p.hull.pointCount;
    }
    else
    {
        p.count = s.type == SHAPE_CAPSULE ? 2 : 1;
        p.radius = s.radius;
    }
    p.c1 = s.c1;
    p.c2 = s.c2;
    return p;
}
float3 pointAt(Points p, uint i)
{
    return p.count > 2 ? hullPoint(p.hull, i) : i == 0 ? p.c1 : p.c2;
}
uint supportOf(Points p, float3 direction)
{
    if (p.count > 2)
        return supportVertex(p.hull, direction);
    return p.count == 2 && dot(direction, p.c2 - p.c1) > 0 ? 1 : 0;
}

// (in A's frame. The simplex begins as the last one ended.)
float distanceOf(Points a, Points b, Xf xb, inout Simplex s, out float3 normal)
{
    for (uint v = 0; v < s.count; ++v)
    {
        uint indexA = s.v[v].indexA, indexB = s.v[v].indexB;
        s.v[v] = simplexVertex(pointAt(a, indexA), indexA, transform(xb, pointAt(b, indexB)), indexB);
    }
    Simplex backup = s;
    float distance2 = FLT_MAX;
    normal = 0;
    for (uint iteration = 0; iteration < 32; ++iteration)
    {
        bool solved = true;
        if (s.count == 1)
            s.v[0].weight = 1;
        else if (s.count == 2)
            solved = solve2(s);
        else if (s.count == 3)
            solved = solve3(s);
        else
            solved = solve4(s);
        if (!solved)
        {
            s = backup;
            break;
        }
        if (s.count == 4)
            return 0;
        float3 closest = 0;
        for (uint i = 0; i < s.count; ++i)
            closest += s.v[i].weight * s.v[i].w;
        float old = distance2;
        distance2 = dot(closest, closest);
        if (distance2 >= old)
        {
            s = backup;
            break;
        }

        float3 direction;
        if (s.count == 1)
            direction = -s.v[0].w;
        else if (s.count == 2)
        {
            float3 ab = s.v[1].w - s.v[0].w;
            direction = cross(cross(ab, -s.v[0].w), ab);
        }
        else
        {
            float3 n = cross(s.v[1].w - s.v[0].w, s.v[2].w - s.v[0].w);
            direction = dot(n, s.v[0].w) < 0 ? n : -n;
        }
        if (dot(direction, direction) < TINY)
            return 0;
        normal = -direction;

        uint indexA = supportOf(a, -direction);
        uint indexB = supportOf(b, invRotate(xb.q, direction));
        backup = s;
        bool duplicate = false;
        for (uint k = 0; k < s.count; ++k)
            duplicate = duplicate || (s.v[k].indexA == indexA && s.v[k].indexB == indexB);
        if (duplicate)
            break;
        s.v[s.count] = simplexVertex(pointAt(a, indexA), indexA, transform(xb, pointAt(b, indexB)), indexB);
        s.count += 1;
    }
    normal = safeNormalize(normal);
    float3 between = 0;
    for (uint j = 0; j < s.count; ++j)
        between += s.v[j].weight * s.v[j].w;
    return all(normal == 0) ? 0 : length(between);
}

// --- time of impact ---

// How far apart they are along an axis that is one of A's (which stays where it is), one of B's or both's.
static const uint AXIS_FIXED = 0;
static const uint AXIS_EDGES = 1;
static const uint AXIS_FACE_A = 2;
static const uint AXIS_FACE_B = 3;
struct Axis
{
    uint kind;
    float3 a, b;
};

uint uniqueCount(uint count, uint3 v)
{
    if (count == 1)
        return 1;
    if (count == 2)
        return v.x != v.y ? 2 : 1;
    return v.x != v.y && v.x != v.z && v.y != v.z ? 3 : v.x == v.y && v.x == v.z ? 1 : 2;
}

Axis findAxis(Points a, Points b, Sweep way, Simplex s, float3 normal, float t)
{
    Axis axis = { AXIS_FIXED, normal, 0 };
    if (s.count == 1)
        return axis;
    uint3 ia = uint3(s.v[0].indexA, s.v[1].indexA, s.v[2].indexA), ib = uint3(s.v[0].indexB, s.v[1].indexB, s.v[2].indexB);
    uint uniqueA = uniqueCount(s.count, ia), uniqueB = uniqueCount(s.count, ib);
    Xf xb = poseAt(way, t);
    if (s.count == 3 && uniqueA == 3)
    {
        float3 v1 = pointAt(a, ia.x), v2 = pointAt(a, ia.y), v3 = pointAt(a, ia.z);
        axis.kind = AXIS_FACE_A;
        axis.a = safeNormalize(cross(v2 - v1, v3 - v1));
        axis.b = (v1 + v2 + v3) / 3;
        if (dot(transform(xb, pointAt(b, ib.x)) - axis.b, axis.a) < 0)
            axis.a = -axis.a;
        return axis;
    }
    if (s.count == 3 && uniqueB == 3)
    {
        float3 v1 = pointAt(b, ib.x), v2 = pointAt(b, ib.y), v3 = pointAt(b, ib.z);
        axis.kind = AXIS_FACE_B;
        axis.a = safeNormalize(cross(v2 - v1, v3 - v1));
        axis.b = (v1 + v2 + v3) / 3;
        if (dot(pointAt(a, ia.x) - transform(xb, axis.b), rotate(xb.q, axis.a)) < 0)
            axis.a = -axis.a;
        return axis;
    }
    if (uniqueA != 2 || uniqueB != 2)
        return axis;
    if (ia.x == ia.y)
        ia.y = ia.z;
    if (ib.x == ib.y)
        ib.y = ib.z;
    float3 v1 = pointAt(a, ia.x), w1 = pointAt(b, ib.x);
    float3 edgeA = safeNormalize(pointAt(a, ia.y) - v1), edgeB = safeNormalize(pointAt(b, ib.y) - w1);
    float3 across = cross(edgeA, rotate(xb.q, edgeB));
    // (nearly parallel ones have none that is good)
    float least = s.count == 2 ? 0.05 : 0.005;
    if (dot(across, across) < least * least)
        return axis;
    if (dot(transform(xb, w1) - v1, across) < 0)
    {
        across = -across;
        edgeB = -edgeB;
    }
    // (the edges' may turn around on the way)
    if (dot(cross(edgeA, rotate(way.q2, edgeB)), across) < 0)
    {
        axis.a = normalize(across);
        return axis;
    }
    axis.kind = AXIS_EDGES;
    axis.a = edgeA;
    axis.b = edgeB;
    return axis;
}

float separationOf(Points a, Points b, Xf xb, Axis axis, uint indexA, uint indexB)
{
    if (axis.kind == AXIS_FACE_A)
        return dot(transform(xb, pointAt(b, indexB)) - axis.b, axis.a);
    if (axis.kind == AXIS_FACE_B)
        return dot(pointAt(a, indexA) - transform(xb, axis.b), rotate(xb.q, axis.a));
    float3 n = axis.kind == AXIS_EDGES ? safeNormalize(cross(axis.a, rotate(xb.q, axis.b))) : axis.a;
    return dot(transform(xb, pointAt(b, indexB)) - pointAt(a, indexA), n);
}

float leastSeparation(Points a, Points b, Xf xb, Axis axis, out uint indexA, out uint indexB)
{
    indexA = 0;
    indexB = 0;
    if (axis.kind == AXIS_FACE_B)
    {
        indexA = supportOf(a, -rotate(xb.q, axis.a));
    }
    else
    {
        float3 n = axis.kind == AXIS_EDGES ? safeNormalize(cross(axis.a, rotate(xb.q, axis.b))) : axis.a;
        if (axis.kind != AXIS_FACE_A)
            indexA = supportOf(a, n);
        indexB = supportOf(b, -invRotate(xb.q, n));
    }
    return separationOf(a, b, xb, axis, indexA, indexB);
}

// How far along its way B gets before it touches A: `most` when it doesn't, 0 when they already do.
float impactOf(Points a, Points b, Sweep way, float most)
{
    float target = max(params.linearSlop, a.radius + b.radius);
    float tolerance = 0.25 * params.linearSlop;
    uint mostPushes = min(a.count + b.count, 64);
    float t1 = 0;
    Simplex s = (Simplex)0;
    s.count = 1;
    for (uint tries = 0; tries < 25; ++tries)
    {
        float3 normal;
        float distance = distanceOf(a, b, poseAt(way, t1), s, normal);
        if (distance <= 0)
            return 0;
        if (distance <= target + tolerance || tries == 24)
            return t1;

        Axis axis = findAxis(a, b, way, s, normal, t1);
        float t2 = most;
        for (uint pushes = 0; pushes < mostPushes; ++pushes)
        {
            uint indexA, indexB;
            float s2 = leastSeparation(a, b, poseAt(way, t2), axis, indexA, indexB);
            if (s2 - target > tolerance)
                return most;
            if (s2 >= target - tolerance)
            {
                t1 = t2;
                break;
            }
            float s1 = separationOf(a, b, poseAt(way, t1), axis, indexA, indexB);
            if (s1 <= target + tolerance)
                return t1;
            // (where the deepest points are at the right distance)
            float low = t1, high = t2;
            for (uint root = 0; root < 50; ++root)
            {
                float t = (root & 1) != 0 ? low + (target - s1) * (high - low) / (s2 - s1) : 0.5 * (low + high);
                float at = separationOf(a, b, poseAt(way, t), axis, indexA, indexB);
                if (abs(at - target) <= tolerance)
                {
                    t2 = t;
                    break;
                }
                if (at > target)
                {
                    low = t;
                    s1 = at;
                }
                else
                {
                    high = t;
                    s2 = at;
                }
            }
        }
    }
    return t1;
}

// (as b3IsShapeFast)
bool isFast(Shape shape, Points points, Sweep way)
{
    float3 middle = shape.type == SHAPE_HULL ? points.hull.center : 0.5 * (shape.c1 + shape.c2);
    float radius = shape.type == SHAPE_HULL ? length(max(shape.c2 - middle, middle - shape.c1))
                                            : 0.5 * length(shape.c2 - shape.c1) + shape.radius;
    float chord = 2 * length(invMulQuat(way.q1, way.q2).xyz);
    float moved = length(transform(poseAt(way, 1), middle) - transform(poseAt(way, 0), middle));
    return moved + chord * radius > shape.fastMotion;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void sweepShapes(uint i : SV_DispatchThreadID)
{
    if (i >= counters[COUNTER_FAST_SHAPES])
        return;
    uint id = lists[LIST_FAST_SHAPES * params.listStride + i];
    Shape shape = shapes[id];
    if ((shape.flags & SHAPE_NO_PAIRS) != 0)
        return;
    Points points = pointsOf(shape);
    Sweep way = wayOfBody(shape.body, bodies[shape.body]);
    if (!isFast(shape, points, way))
        return;
    float3 lower, upper, lower2, upper2;
    Xf from = poseAt(way, 0), to = poseAt(way, 1);
    boundsOf(shape, from.q, from.p, lower, upper);
    boundsOf(shape, to.q, to.p, lower2, upper2);
    lower = min(lower - speculativeDistance(), lower2);
    upper = max(upper + speculativeDistance(), upper2);

    float fraction = 1;
    uint stack[48];
    uint depth = 0;
    uint pair = 0, inPair = 1;  // (as findStaticPairs)
    for (;;)
    {
        for (uint k = 0; k < inPair; ++k)
        {
            TreeNode node = staticNodes[pair + k];
            if (any(lower > node.upper) || any(node.lower > upper))
                continue;
            if ((node.flagIndex & LEAF_NODE) == 0)
            {
                if (depth < 48)
                    stack[depth++] = node.flagIndex & NODE_INDEX;
                continue;
            }
            Shape other = shapes[node.shape];
            if (!filtersMatch(shape, other))
                continue;
            if ((other.flags & SHAPE_NO_PAIRS) != 0)
            {
                InterlockedMin(bodyColors[shape.body], WAY_IS_THE_CPUS);
                return;
            }
            // (all of it in the frame of what doesn't move)
            Body body = bodies[other.body];
            Xf still = { body.q, body.p };
            Sweep there = way;
            there.c1 = invTransform(still, way.c1);
            there.c2 = invTransform(still, way.c2);
            there.q1 = invMulQuat(still.q, way.q1);
            there.q2 = invMulQuat(still.q, way.q2);
            float t = impactOf(pointsOf(other), points, there, fraction);
            if (t > 0)
                fraction = min(fraction, t);
        }
        if (depth == 0)
            break;
        pair = stack[--depth];
        inPair = 2;
    }
    if (fraction < 1)
        InterlockedMin(bodyColors[shape.body], asuint(fraction));
}

[shader("compute")]
[numthreads(64, 1, 1)]
void stopBodies(uint i : SV_DispatchThreadID)
{
    if (i >= counters[COUNTER_FAST_BODIES])
        return;
    uint id = lists[LIST_FAST_BODIES * params.listStride + i];
    uint bits = bodyColors[id];
    if (bits == asuint(1.0))
        return;
    Body body = bodies[id];
    if (bits == WAY_IS_THE_CPUS)
    {
        handOver(id, solverStates[solverOf(id)], body.flags);
        bodies[id].flags = body.flags | BODY_HANDED_OVER;
        return;
    }
    InterlockedAdd(counters[COUNTER_SWEPT], 1);
    float fraction = asfloat(bits);
    Sweep way = wayOfBody(id, body);
    body.q = turnAt(way, fraction);
    body.center = lerp(way.c1, way.c2, fraction);
    body.p = body.center - rotate(body.q, way.localCenter);
    body.flags |= BODY_HAD_TOI;
    bodies[id] = body;

    BodyProps props = bodyProps[id];
    Mass mass = masses[id];
    turnInertia(mass, props, body.q);
    mass.flags |= BODY_HAD_TOI;
    masses[id] = mass;

    // (without the gravity of the time it didn't move in)
    State s = states[id];
    s.v -= (1 - fraction) * params.dt * props.gravityScale * params.gravity;
    packInertia(s, mass.invMass, inertiaOf(mass));
    states[id] = s;
    tell(id, body, s);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void finishFastShapes(uint i : SV_DispatchThreadID)
{
    if (i >= counters[COUNTER_FAST_SHAPES])
        return;
    uint id = lists[LIST_FAST_SHAPES * params.listStride + i];
    Shape shape = shapes[id];
    Body body = bodies[shape.body];
    if ((body.flags & BODY_HANDED_OVER) == 0)
        finishBox(id, shape, body);
}
