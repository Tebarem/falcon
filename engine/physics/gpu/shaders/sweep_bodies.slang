// Continuous collision sweeping on the GPU for fast bodies (updated for det_math.slang & SHAPE_BOX).
#include "finished_bodies.slang"
#include "hulls.slang"

[[vk::binding(17, 0)]] StructuredBuffer<TreeNode> staticNodes : register(t1);
[[vk::binding(13, 0)]] RWStructuredBuffer<uint> dispatchArgs : register(u13);

[shader("compute")]
[numthreads(1, 1, 1)]
void writeSweepArgs()
{
    writeDispatchArgs(dispatchArgs, ARGS_FAST_BODIES, (counters[CTR_FAST_BODIES] + 63u) / 64u);
    writeDispatchArgs(dispatchArgs, ARGS_FAST_SHAPES, (counters[CTR_FAST_SHAPES] + 63u) / 64u);
}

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
    float4 q1 = detDot(s.q1, s.q2) < 0.0 ? -s.q1 : s.q1;
    return detNormalizeQuat(q1 + t * (s.q2 - q1));
}

Xf poseAt(Sweep s, float t)
{
    Xf x;
    x.q = turnAt(s, t);
    x.p = (s.c1 + t * (s.c2 - s.c1)) - rotate(x.q, s.localCenter);
    return x;
}

Sweep wayOfBody(uint id, Body body)
{
    State s = solverStates[solverOf(id)];
    float4 dq = turnOf(s);
    Sweep w;
    w.c2 = body.center;
    w.q2 = body.q;
    w.c1 = body.center - s.dp;
    w.q1 = detNormalizeQuat(mulQuat(float4(-dq.xyz, dq.w), body.q));
    w.localCenter = bodyProps[id].localCenter;
    return w;
}

// --- points (hull corners, analytical OBB 8 corners, or 1-2 round shape centers) ---

struct Points
{
    Hull hull;
    float3 c1, c2;
    float3 boxCenter, halfExtents;
    float4 boxQ;
    uint count;
    uint isBox;
    float radius;
};

Points pointsOf(ShapeGeom s)
{
    Points p = (Points)0;
    if (s.type == SHAPE_BOX)
    {
        p.count = 8u;
        p.isBox = 1u;
        p.boxCenter = s.boxCenter;
        p.halfExtents = s.halfExtents;
        p.boxQ = s.q;
        p.radius = 0.0;
    }
    else if (s.type == SHAPE_HULL)
    {
        p.hull = loadHull(s.hull);
        p.count = p.hull.pointCount;
    }
    else
    {
        p.count = s.type == SHAPE_CAPSULE ? 2u : 1u;
        p.radius = s.radius;
    }
    p.c1 = s.c1;
    p.c2 = s.c2;
    return p;
}

float3 pointAt(Points p, uint i)
{
    if (p.isBox != 0u)
    {
        float3 h = p.halfExtents;
        float3 corner = float3((i & 1u) != 0u ? h.x : -h.x,
                               (i & 2u) != 0u ? h.y : -h.y,
                               (i & 4u) != 0u ? h.z : -h.z);
        return p.boxCenter + rotate(p.boxQ, corner);
    }
    return p.count > 2u ? hullPoint(p.hull, i) : i == 0u ? p.c1 : p.c2;
}

uint supportOf(Points p, float3 direction)
{
    if (p.isBox != 0u)
    {
        float3 ld = invRotate(p.boxQ, direction);
        return (ld.x >= 0.0 ? 1u : 0u) | (ld.y >= 0.0 ? 2u : 0u) | (ld.z >= 0.0 ? 4u : 0u);
    }
    if (p.count > 2u)
        return supportVertex(p.hull, direction);
    return p.count == 2u && detDot(direction, p.c2 - p.c1) > 0.0 ? 1u : 0u;
}

// Deterministic GJK distance in A's frame (simplex starts as the previous one ended).
float distanceOf(Points a, Points b, Xf xb, inout Simplex s, out float3 normal)
{
    for (uint v = 0u; v < s.count; ++v)
    {
        uint indexA = s.v[v].indexA, indexB = s.v[v].indexB;
        s.v[v] = simplexVertex(pointAt(a, indexA), indexA, transform(xb, pointAt(b, indexB)), indexB);
    }
    Simplex backup = s;
    float distance2 = DET_FLT_MAX;
    normal = float3(0.0, 0.0, 0.0);
    for (uint iteration = 0u; iteration < 32u; ++iteration)
    {
        bool solved = true;
        if (s.count == 1u)
            s.v[0].weight = 1.0;
        else if (s.count == 2u)
            solved = solve2(s);
        else if (s.count == 3u)
            solved = solve3(s);
        else
            solved = solve4(s);
        if (!solved)
        {
            s = backup;
            break;
        }
        if (s.count == 4u)
            return 0.0;
        float3 closest = float3(0.0, 0.0, 0.0);
        for (uint i = 0u; i < s.count; ++i)
            closest += s.v[i].weight * s.v[i].w;
        float old = distance2;
        distance2 = detDot(closest, closest);
        if (distance2 >= old)
        {
            s = backup;
            break;
        }

        float3 direction;
        if (s.count == 1u)
            direction = -s.v[0].w;
        else if (s.count == 2u)
        {
            float3 ab = s.v[1].w - s.v[0].w;
            direction = detCross(detCross(ab, -s.v[0].w), ab);
        }
        else
        {
            float3 n = detCross(s.v[1].w - s.v[0].w, s.v[2].w - s.v[0].w);
            direction = detDot(n, s.v[0].w) < 0.0 ? n : -n;
        }
        if (detDot(direction, direction) < TINY)
            return 0.0;
        normal = -direction;

        uint indexA = supportOf(a, -direction);
        uint indexB = supportOf(b, invRotate(xb.q, direction));
        backup = s;
        bool duplicate = false;
        for (uint k = 0u; k < s.count; ++k)
            duplicate = duplicate || (s.v[k].indexA == indexA && s.v[k].indexB == indexB);
        if (duplicate)
            break;
        s.v[s.count] = simplexVertex(pointAt(a, indexA), indexA, transform(xb, pointAt(b, indexB)), indexB);
        s.count += 1u;
    }
    normal = detSafeNormalize(normal);
    float3 between = float3(0.0, 0.0, 0.0);
    for (uint j = 0u; j < s.count; ++j)
        between += s.v[j].weight * s.v[j].w;
    return all(normal == 0.0) ? 0.0 : detLength(between);
}

// --- deterministic time of impact ---

static const uint AXIS_FIXED = 0u;
static const uint AXIS_EDGES = 1u;
static const uint AXIS_FACE_A = 2u;
static const uint AXIS_FACE_B = 3u;
struct Axis
{
    uint kind;
    float3 a, b;
};

uint uniqueCount(uint count, uint3 v)
{
    if (count == 1u)
        return 1u;
    if (count == 2u)
        return v.x != v.y ? 2u : 1u;
    return v.x != v.y && v.x != v.z && v.y != v.z ? 3u : v.x == v.y && v.x == v.z ? 1u : 2u;
}

Axis findAxis(Points a, Points b, Sweep way, Simplex s, float3 normal, float t)
{
    Axis axis = { AXIS_FIXED, normal, float3(0.0, 0.0, 0.0) };
    if (s.count == 1u)
        return axis;
    uint3 ia = uint3(s.v[0].indexA, s.v[1].indexA, s.v[2].indexA);
    uint3 ib = uint3(s.v[0].indexB, s.v[1].indexB, s.v[2].indexB);
    uint uniqueA = uniqueCount(s.count, ia), uniqueB = uniqueCount(s.count, ib);
    Xf xb = poseAt(way, t);
    if (s.count == 3u && uniqueA == 3u)
    {
        float3 v1 = pointAt(a, ia.x), v2 = pointAt(a, ia.y), v3 = pointAt(a, ia.z);
        axis.kind = AXIS_FACE_A;
        axis.a = detSafeNormalize(detCross(v2 - v1, v3 - v1));
        axis.b = (v1 + v2 + v3) * detRcp(3.0);
        if (detDot(transform(xb, pointAt(b, ib.x)) - axis.b, axis.a) < 0.0)
            axis.a = -axis.a;
        return axis;
    }
    if (s.count == 3u && uniqueB == 3u)
    {
        float3 v1 = pointAt(b, ib.x), v2 = pointAt(b, ib.y), v3 = pointAt(b, ib.z);
        axis.kind = AXIS_FACE_B;
        axis.a = detSafeNormalize(detCross(v2 - v1, v3 - v1));
        axis.b = (v1 + v2 + v3) * detRcp(3.0);
        if (detDot(pointAt(a, ia.x) - transform(xb, axis.b), rotate(xb.q, axis.a)) < 0.0)
            axis.a = -axis.a;
        return axis;
    }
    if (uniqueA != 2u || uniqueB != 2u)
        return axis;
    if (ia.x == ia.y)
        ia.y = ia.z;
    if (ib.x == ib.y)
        ib.y = ib.z;
    float3 v1 = pointAt(a, ia.x), w1 = pointAt(b, ib.x);
    float3 edgeA = detSafeNormalize(pointAt(a, ia.y) - v1);
    float3 edgeB = detSafeNormalize(pointAt(b, ib.y) - w1);
    float3 across = detCross(edgeA, rotate(xb.q, edgeB));
    float least = s.count == 2u ? 0.05 : 0.005;
    if (detDot(across, across) < least * least)
        return axis;
    if (detDot(transform(xb, w1) - v1, across) < 0.0)
    {
        across = -across;
        edgeB = -edgeB;
    }
    if (detDot(detCross(edgeA, rotate(way.q2, edgeB)), across) < 0.0)
    {
        axis.a = detSafeNormalize(across);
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
        return detDot(transform(xb, pointAt(b, indexB)) - axis.b, axis.a);
    if (axis.kind == AXIS_FACE_B)
        return detDot(pointAt(a, indexA) - transform(xb, axis.b), rotate(xb.q, axis.a));
    float3 n = axis.kind == AXIS_EDGES ? detSafeNormalize(detCross(axis.a, rotate(xb.q, axis.b))) : axis.a;
    return detDot(transform(xb, pointAt(b, indexB)) - pointAt(a, indexA), n);
}

float leastSeparation(Points a, Points b, Xf xb, Axis axis, out uint indexA, out uint indexB)
{
    indexA = 0u;
    indexB = 0u;
    if (axis.kind == AXIS_FACE_B)
    {
        indexA = supportOf(a, -rotate(xb.q, axis.a));
    }
    else
    {
        float3 n = axis.kind == AXIS_EDGES ? detSafeNormalize(detCross(axis.a, rotate(xb.q, axis.b))) : axis.a;
        if (axis.kind != AXIS_FACE_A)
            indexA = supportOf(a, n);
        indexB = supportOf(b, -invRotate(xb.q, n));
    }
    return separationOf(a, b, xb, axis, indexA, indexB);
}

// Fraction of `way` in [0, most] before B touches A (`most` if no hit, 0 if already touching).
float impactOf(Points a, Points b, Sweep way, float most)
{
    float target = max(params.linearSlop, a.radius + b.radius);
    float tolerance = 0.25 * params.linearSlop;
    uint mostPushes = min(a.count + b.count, 64u);
    float t1 = 0.0;
    Simplex s = (Simplex)0;
    s.count = 1u;
    for (uint tries = 0u; tries < 25u; ++tries)
    {
        float3 normal;
        float distance = distanceOf(a, b, poseAt(way, t1), s, normal);
        if (distance <= 0.0)
            return 0.0;
        if (distance <= target + tolerance || tries == 24u)
            return t1;

        Axis axis = findAxis(a, b, way, s, normal, t1);
        float t2 = most;
        for (uint pushes = 0u; pushes < mostPushes; ++pushes)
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
            float low = t1, high = t2;
            for (uint root = 0u; root < 50u; ++root)
            {
                float t = ((root & 1u) != 0u && abs(s2 - s1) > TINY)
                            ? low + detDiv((target - s1) * (high - low), s2 - s1)
                            : 0.5 * (low + high);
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

[shader("compute")]
[numthreads(64, 1, 1)]
void sweepShapes(uint i : SV_DispatchThreadID)
{
    if (i >= counters[CTR_FAST_SHAPES])
        return;
    uint id = lists[params.offSortIds + i];
    ShapeGeom shape = shapes[id];
    if ((shape.flags & SHAPE_NO_PAIRS) != 0u)
        return;
    Points points = pointsOf(shape);
    Sweep way = wayOfBody(shape.body, bodies[shape.body]);
    float3 mid = shape.type == SHAPE_BOX ? shape.boxCenter
               : shape.type == SHAPE_HULL ? points.hull.center
               : 0.5 * (shape.c1 + shape.c2);
    float radius = shape.type == SHAPE_BOX ? detLength(shape.halfExtents)
                 : shape.type == SHAPE_HULL ? detLength(max(shape.c2 - mid, mid - shape.c1))
                 : 0.5 * detLength(shape.c2 - shape.c1) + shape.radius;
    float chord = 2.0 * detLength(invMulQuat(way.q1, way.q2).xyz);
    float moved = detLength(transform(poseAt(way, 1.0), mid) - transform(poseAt(way, 0.0), mid));
    if (moved + chord * radius <= shapeMats[id].fastMotion)
        return;
    float3 lower, upper, lower2, upper2;
    Xf from = poseAt(way, 0.0), to = poseAt(way, 1.0);
    boundsOf(shape, from.q, from.p, lower, upper);
    boundsOf(shape, to.q, to.p, lower2, upper2);
    lower = min(lower - speculativeDistance(), lower2);
    upper = max(upper + speculativeDistance(), upper2);

    float fraction = 1.0;
    uint stack[48];
    uint depth = 0u;
    uint pair = 0u, inPair = 1u;
    uint maxIter = min(512u, params.shapeStride + 64u);
    for (uint iter = 0u; iter < maxIter; ++iter)
    {
        for (uint k = 0u; k < inPair; ++k)
        {
            TreeNode node = staticNodes[pair + k];
            if (any(lower > node.upper) || any(node.lower > upper))
                continue;
            if ((node.flagIndex & LEAF_NODE) == 0u)
            {
                if (depth < 48u)
                    stack[depth++] = node.flagIndex & NODE_INDEX;
                continue;
            }
            ShapeGeom other = shapes[node.shape];
            if (!filtersMatch(shapeMats[id], shapeMats[node.shape]))
                continue;
            if ((other.flags & SHAPE_NO_PAIRS) != 0u)
            {
                InterlockedMin(tileMap[wayBitsAt(shape.body)], WAY_IS_THE_CPUS);
                return;
            }
            Body body = bodies[other.body];
            Xf still = { body.q, body.p };
            Sweep there = way;
            there.c1 = invTransform(still, way.c1);
            there.c2 = invTransform(still, way.c2);
            there.q1 = invMulQuat(still.q, way.q1);
            there.q2 = invMulQuat(still.q, way.q2);
            float t = impactOf(pointsOf(other), points, there, fraction);
            if (t > 0.0)
                fraction = min(fraction, t);
        }
        if (depth == 0u)
            break;
        pair = stack[--depth];
        inPair = 2u;
    }
    if (fraction < 1.0)
        InterlockedMin(tileMap[wayBitsAt(shape.body)], asuint(fraction));
}

[shader("compute")]
[numthreads(64, 1, 1)]
void stopBodies(uint i : SV_DispatchThreadID)
{
    if (i >= counters[CTR_FAST_BODIES])
        return;
    uint id = lists[params.offActiveIds + i];
    uint bits = tileMap[wayBitsAt(id)];
    if (bits == asuint(1.0))
        return;
    Body body = bodies[id];
    if (bits == WAY_IS_THE_CPUS)
    {
        handOver(id, solverStates[solverOf(id)], body.flags);
        bodies[id].flags = body.flags | BODY_HANDED_OVER;
        return;
    }
    InterlockedAdd(counters[CTR_SWEPT], 1u);
    float fraction = asfloat(bits);
    Sweep way = wayOfBody(id, body);
    body.q = turnAt(way, fraction);
    body.center = way.c1 + fraction * (way.c2 - way.c1);
    body.p = body.center - rotate(body.q, way.localCenter);
    body.flags |= BODY_HAD_TOI;
    bodies[id] = body;

    BodyProps props = bodyProps[id];
    Mass mass = masses[id];
    turnInertia(mass, props, body.q);
    mass.flags |= BODY_HAD_TOI;
    masses[id] = mass;

    State s = states[id];
    s.v -= (1.0 - fraction) * params.dt * props.gravityScale * params.gravity;
    packInertia(s, mass.invMass, inertiaOf(mass));
    states[id] = s;
    tell(id, body, s);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void finishFastShapes(uint i : SV_DispatchThreadID)
{
    if (i >= counters[CTR_FAST_SHAPES])
        return;
    uint id = lists[params.offSortIds + i];
    ShapeGeom shape = shapes[id];
    Body body = bodies[shape.body];
    if ((body.flags & BODY_HANDED_OVER) == 0u)
        finishBox(id, shape, shapeMats[id], body);
}
