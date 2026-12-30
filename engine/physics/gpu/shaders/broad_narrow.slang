// Split high-occupancy broad-phase + uniform narrow-phase kernels (100% det_math.slang).
// - Broad kernels (broadActive, broadFrozen, broadLarge, broadStatic) are tiny (<10 KB SPIR-V):
//   ZERO collideBoxes, ZERO emitContact, ZERO register spills. broadActive scans contiguous
//   32B cellEntries[] (aliased to constraints[]) sequentially with a 30-bit exact cell tag!
// - Narrow kernels (narrowRound, narrowBox) run uniformly over homogeneous pair queues
//   (round pairs vs box pairs); arbitrary convex hulls go to hullQueue[] (narrow_phase.slang).
#include "contact_emit.slang"

[[vk::binding(17, 0)]] StructuredBuffer<TreeNode> staticNodes : register(t1);
[[vk::binding(13, 0)]] RWStructuredBuffer<uint> dispatchArgs : register(u13);
// Aliased to constraints[] during broad-phase (32B Aabb per active shape; lower.w = shapeId, upper.w = tag | rank<<30).
[[vk::binding(14, 0)]] RWStructuredBuffer<Aabb> cellEntries : register(u14);

bool aabbOverlap(Aabb a, Aabb b)
{
    return all(a.lower <= b.upper) && all(b.lower <= a.upper);
}

bool aabbOverlapRaw(float3 aMin, float3 aMax, float3 bMin, float3 bMax)
{
    return all(aMin <= bMax) && all(bMin <= aMax);
}

// Thin pair filter & homogeneous queue router: ZERO narrow-phase code, ZERO body/state reads on non-overlap.
void queuePair(uint rawA, uint rawB, uint bodyA, uint rankA, uint rankB)
{
    uint bodyB = shapes[rawB].body;
    if (bodyA == bodyB)
        return;
    uint idA = min(rawA, rawB);
    uint idB = max(rawA, rawB);
    uint maxRank = max(rankA, rankB);
    if (maxRank == 3u)
    {
        uint slot;
#if !defined(FALCON_PORTABLE) && !defined(FALCON_WGSL)
        waveAppendSlot(counters, CTR_HULL_QUEUE, true, slot);
#else
        InterlockedAdd(counters[CTR_HULL_QUEUE], 1u, slot);
#endif
        if (slot < params.constraintCapacity)
        {
            lists[params.offHullQueue + 2u * slot] = idA;
            lists[params.offHullQueue + 2u * slot + 1u] = idB;
        }
        else
        {
            InterlockedAdd(counters[CTR_DROPPED], 1u);
        }
    }
    else if (maxRank == 2u)
    {
        uint slot;
#if !defined(FALCON_PORTABLE) && !defined(FALCON_WGSL)
        waveAppendSlot(counters, CTR_BOX_QUEUE, true, slot);
#else
        InterlockedAdd(counters[CTR_BOX_QUEUE], 1u, slot);
#endif
        if (slot < params.constraintCapacity)
        {
            lists[params.offBoxQueue + 2u * slot] = idA;
            lists[params.offBoxQueue + 2u * slot + 1u] = idB;
        }
        else
        {
            InterlockedAdd(counters[CTR_DROPPED], 1u);
        }
    }
    else
    {
        uint slot;
#if !defined(FALCON_PORTABLE) && !defined(FALCON_WGSL)
        waveAppendSlot(counters, CTR_ROUND_QUEUE, true, slot);
#else
        InterlockedAdd(counters[CTR_ROUND_QUEUE], 1u, slot);
#endif
        if (slot < params.constraintCapacity)
        {
            lists[params.offRoundQueue + 2u * slot] = idA;
            lists[params.offRoundQueue + 2u * slot + 1u] = idB;
        }
        else
        {
            InterlockedAdd(counters[CTR_DROPPED], 1u);
        }
    }
}

void queuePairFromId(uint rawA, uint rawB, uint bodyA, uint rankA)
{
    ShapeGeom gB = shapes[rawB];
    if ((gB.flags & SHAPE_NO_PAIRS) != 0u || gB.body == bodyA)
        return;
    queuePair(rawA, rawB, bodyA, rankA, shapeRankOf(gB.type));
}

// --- 14-cell half-neighborhood offsets (guarantees every overlapping pair is tested EXACTLY once!) ---
static const int3 kHalfNeighbors[14] = {
    int3(0, 0, 0),
    int3(1, 0, 0),
    int3(-1, 1, 0), int3(0, 1, 0), int3(1, 1, 0),
    int3(-1, -1, 1), int3(0, -1, 1), int3(1, -1, 1),
    int3(-1, 0, 1), int3(0, 0, 1), int3(1, 0, 1),
    int3(-1, 1, 1), int3(0, 1, 1), int3(1, 1, 1),
};

[shader("compute")]
[numthreads(64, 1, 1)]
void broadActive(uint s : SV_DispatchThreadID)
{
    if (s >= counters[CTR_ACTIVE])
        return;
    uint bodyId = tileMap[sortedToBodyAt(s)];
    if (bodyId == NO_TILE)
        return;
    uint gridSize = params.gridMask + 1u;
    uint maxShapes = min(64u, params.shapeStride + 1u);
    Body body = bodies[bodyId];
    for (uint id = body.headShape, guard = 0u; id != NO_SHAPE && id < params.shapeStride && guard < maxShapes; id = shapes[id].nextShape, ++guard)
    {
        ShapeGeom g = shapes[id];
        if ((g.flags & SHAPE_NO_PAIRS) != 0u)
            continue;
        Aabb fat = aabbs[id];
        if (fat.lower.x > fat.upper.x)
            continue;
        float3 lower, upper;
        tightBoundsOf(g, body, lower, upper);
        float3 size = upper - lower;
        if (max(size.x, max(size.y, size.z)) > params.cellSize)
            continue;
        uint myRank = shapeRankOf(g.type);
        bool mySphere = (myRank == 0u);
        float3 myC = 0.5 * (lower + upper);
        float myR = 0.5 * (upper.x - lower.x);
        int3 myCell = cellOfPoint(myC, params.invCellSize);

        for (uint n = 0u; n < 14u; ++n)
        {
            int3 nc = myCell + kHalfNeighbors[n];
            uint ncTag = packCellTag(nc);
            uint bucket = hashCellMask(nc, params.gridMask);
            uint start = grid[bucket];
            uint count = grid[gridSize + bucket];
            for (uint k = 0u; k < count; ++k)
            {
                Aabb e = cellEntries[start + k];
                if ((e.moved & 0x3FFFFFFFu) != ncTag)
                    continue;
                if (n == 0u && e.id <= id)
                    continue;
                if (!aabbOverlapRaw(lower, upper, e.lower, e.upper))
                    continue;
                uint eRank = e.moved >> 30u;
                if (mySphere && eRank == 0u)
                {
                    float3 eC = 0.5 * (e.lower + e.upper);
                    float eR = 0.5 * (e.upper.x - e.lower.x);
                    float3 diff = eC - myC;
                    float sumR = myR + eR;
                    if (detDot(diff, diff) > sumR * sumR)
                        continue;
                }
                queuePair(id, e.id, bodyId, myRank, eRank);
            }
        }
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void broadFrozen(uint s : SV_DispatchThreadID)
{
    if (s >= counters[CTR_ACTIVE] || counters[CTR_FROZEN] == 0u)
        return;
    uint bodyId = tileMap[sortedToBodyAt(s)];
    if (bodyId == NO_TILE)
        return;
    uint N = params.frozenGridMask + 1u;
    uint maxShapes = min(64u, params.shapeStride + 1u);
    Body body = bodies[bodyId];
    for (uint id = body.headShape, guard = 0u; id != NO_SHAPE && id < params.shapeStride && guard < maxShapes; id = shapes[id].nextShape, ++guard)
    {
        ShapeGeom g = shapes[id];
        if ((g.flags & SHAPE_NO_PAIRS) != 0u)
            continue;
        Aabb box = aabbs[id];
        if (box.lower.x > box.upper.x)
            continue;
        float3 tLower, tUpper;
        tightBoundsOf(g, body, tLower, tUpper);
        float3 tSize = tUpper - tLower;
        if (max(tSize.x, max(tSize.y, tSize.z)) > params.cellSize)
            continue;
        uint myRank = shapeRankOf(g.type);
        int3 myCell = cellOfPoint(0.5 * (tLower + tUpper), params.invCellSize);
        for (int dz = -1; dz <= 1; ++dz)
        for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
        {
            int3 nc = myCell + int3(dx, dy, dz);
            uint ncTag = packCellTag(nc);
            uint bucket = hashCellMask(nc, params.frozenGridMask);
            uint start = frozenGrid[bucket];
            uint count = frozenGrid[N + bucket];
            for (uint k = 0u; k < count; ++k)
            {
                Aabb e = cellEntries[start + k];
                if ((e.moved & 0x3FFFFFFFu) != ncTag)
                    continue;
                if (!aabbOverlapRaw(tLower, tUpper, e.lower, e.upper))
                    continue;
                queuePair(id, e.id, bodyId, myRank, e.moved >> 30u);
            }
        }
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void broadLarge(uint id : SV_DispatchThreadID)
{
    uint largeCount = counters[CTR_LARGE];
    if (id >= push.count || largeCount == 0u)
        return;
    ShapeGeom g = shapes[id];
    if ((g.flags & SHAPE_NO_PAIRS) != 0u)
        return;
    uint bFlags = bodies[g.body].flags;
    if ((bFlags & BODY_AWAKE) == 0u || (bFlags & (BODY_STATIC | BODY_ASLEEP)) != 0u)
        return;
    Aabb box = aabbs[id];
    if (box.lower.x > box.upper.x)
        return;
    uint myRank = shapeRankOf(g.type);
    float3 tLower, tUpper;
    tightBoundsOf(g, bodies[g.body], tLower, tUpper);
    bool inLargeList = max(tUpper.x - tLower.x, max(tUpper.y - tLower.y, tUpper.z - tLower.z)) > params.cellSize &&
                       (bFlags & BODY_FROZEN) == 0u;
    for (uint k = 0u; k < largeCount; ++k)
    {
        uint other = lists[push.start + k];
        if (other == id || (inLargeList && other < id))
            continue;
        if (aabbOverlap(box, aabbs[other]))
            queuePairFromId(id, other, g.body, myRank);
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void broadStatic(uint s : SV_DispatchThreadID)
{
    if (s >= counters[CTR_ACTIVE])
        return;
    uint bodyId = tileMap[sortedToBodyAt(s)];
    if (bodyId == NO_TILE)
        return;
    uint maxShapes = min(64u, params.shapeStride + 1u);
    uint maxIter = min(512u, params.shapeStride + 64u);
    Body body = bodies[bodyId];
    for (uint id = body.headShape, guard = 0u; id != NO_SHAPE && id < params.shapeStride && guard < maxShapes; id = shapes[id].nextShape, ++guard)
    {
        ShapeGeom g = shapes[id];
        if ((g.flags & SHAPE_NO_PAIRS) != 0u)
            continue;
        Aabb box = aabbs[id];
        if (box.lower.x > box.upper.x)
            continue;
        float3 lower, upper;
        tightBoundsOf(g, body, lower, upper);
        uint myRank = shapeRankOf(g.type);
        uint stack[48];
        uint depth = 0u;
        uint pair = 0u, inPair = 1u;
        for (uint iter = 0u; iter < maxIter; ++iter)
        {
            for (uint k = 0u; k < inPair; ++k)
            {
                TreeNode node = staticNodes[pair + k];
                if (any(lower > node.upper) || any(node.lower > upper))
                    continue;
                if ((node.flagIndex & LEAF_NODE) != 0u)
                    queuePairFromId(id, node.shape, bodyId, myRank);
                else if (depth < 48u)
                    stack[depth++] = node.flagIndex & NODE_INDEX;
            }
            if (depth == 0u)
                break;
            pair = stack[--depth];
            inPair = 2u;
        }
    }
}

// --- Shared pair legality predicate for narrow kernels ---

bool mayCollide(ShapeGeom gA, ShapeMat mA, Body bA, ShapeGeom gB, ShapeMat mB, Body bB)
{
    if (gA.body == gB.body || ((gA.flags | gB.flags) & SHAPE_NO_PAIRS) != 0u || !filtersMatch(mA, mB))
        return false;
    bool anyDynamic = ((bA.flags | bB.flags) & (BODY_DYNAMIC | BODY_FROZEN | BODY_ASLEEP_DYNAMIC)) != 0u;
    bool anyAwake = (bA.flags & (BODY_STATIC | BODY_ASLEEP)) == 0u || (bB.flags & (BODY_STATIC | BODY_ASLEEP)) == 0u;
    return anyDynamic && anyAwake;
}

// --- Analytical segment & round-shape helpers (100% det_math.slang) ---

float3 closestOnSegment(float3 a, float3 b, float3 q)
{
    float3 ab = b - a;
    float alpha = detDot(ab, q - a);
    if (alpha <= 0.0)
        return a;
    float d = detDot(ab, ab);
    return alpha > d ? b : a + detDiv(alpha, d) * ab;
}

void closestOfSegments(float3 p1, float3 q1, float3 p2, float3 q2, out float3 x1, out float3 x2)
{
    float3 d1 = q1 - p1, d2 = q2 - p2, r = p1 - p2;
    float a = detDot(d1, d1), b = detDot(d1, d2), c = detDot(d1, r), e = detDot(d2, d2), f = detDot(d2, r);
    float s1 = 0.0, s2 = 0.0;
    bool small1 = a < 100.0 * FLT_EPS, small2 = e < 100.0 * FLT_EPS;
    if (small1 && !small2)
        s2 = saturate(detDiv(f, e));
    else if (small2 && !small1)
        s1 = saturate(detDiv(-c, a));
    else if (!small1)
    {
        float denominator = a * e - b * b;
        s1 = denominator > TINY ? saturate(detDiv(b * f - c * e, denominator)) : 0.0;
        s2 = detDiv(b * s1 + f, e);
        if (s2 < 0.0)
        {
            s1 = saturate(detDiv(-c, a));
            s2 = 0.0;
        }
        else if (s2 > 1.0)
        {
            s1 = saturate(detDiv(b - c, a));
            s2 = 1.0;
        }
    }
    x1 = p1 + s1 * d1;
    x2 = p2 + s2 * d2;
}

struct ClipVert
{
    float3 p;
    uint pair;
};

uint clipSeg(inout ClipVert s[2], float3 normal, float offset)
{
    ClipVert v1 = s[0], v2 = s[1];
    float d1 = detDot(normal, v1.p) - offset, d2 = detDot(normal, v2.p) - offset;
    uint count = 0u;
    if (d1 <= 0.0)
        s[count++] = v1;
    if (d2 <= 0.0)
        s[count++] = v2;
    if (d1 * d2 < 0.0)
    {
        float t = detDiv(d1, d1 - d2);
        s[count].p = (1.0 - t) * v1.p + t * v2.p;
        s[count].pair = d1 > 0.0 ? v1.pair : v2.pair;
        count += 1u;
    }
    return count;
}

LocalManifold collideCapsules(float3 a1, float3 a2, float rA, float3 b1, float3 b2, float rB)
{
    LocalManifold none = (LocalManifold)0;
    float radius = rA + rB;
    float maxDistance = radius + speculativeDistance();
    float minDistance = 0.01 * params.linearSlop;
    float3 x1, x2;
    closestOfSegments(a1, a2, b1, b2, x1, x2);
    float3 offset = x2 - x1;
    float d2 = detDot(offset, offset);
    if (d2 > maxDistance * maxDistance || d2 < minDistance * minDistance)
        return none;
    float lenA = detLength(a2 - a1), lenB = detLength(b2 - b1);
    if (lenA < params.linearSlop || lenB < params.linearSlop)
        return none;
    float3 edgeA = (a2 - a1) * detRcp(lenA);
    float3 edgeB = (b2 - b1) * detRcp(lenB);
    float3 axis = detCross(edgeA, edgeB);
    if (detDot(axis, axis) < 0.0025)
    {
        ClipVert s[2];
        s[0] = { b1, 0u };
        s[1] = { b2, makePair(0u, 1u, 0u, 1u) };
        uint count = clipSeg(s, -edgeA, -detDot(edgeA, a1));
        if (count == 2u)
            count = clipSeg(s, edgeA, detDot(edgeA, a2));
        if (count == 2u)
        {
            float3 c1 = closestOnSegment(a1, a2, s[0].p), c2 = closestOnSegment(a1, a2, s[1].p);
            float d1 = detLength(c1 - s[0].p), dist2 = detLength(c2 - s[1].p);
            if (d1 <= radius && dist2 <= radius && d1 >= minDistance && dist2 >= minDistance)
            {
                float3 n1 = (s[0].p - c1) * detRcp(d1);
                float3 n2 = (s[1].p - c2) * detRcp(dist2);
                LocalManifold m = none;
                m.normal = detSafeNormalize(n1 + n2);
                m.count = 2u;
                m.position[0] = 0.5 * (s[0].p + rA * n1 + c1 - rB * m.normal);
                m.position[1] = 0.5 * (s[1].p + rA * n2 + c2 - rB * m.normal);
                m.separation[0] = d1 - radius;
                m.separation[1] = dist2 - radius;
                m.pair[0] = s[0].pair;
                m.pair[1] = s[1].pair;
                return m;
            }
        }
    }
    float dist = detSqrt(d2);
    float3 n = offset * detRcp(dist);
    return onePoint(n, 0.5 * (x1 + rA * n + x2 - rB * n), dist - radius, 0u);
}

LocalManifold collideSphereSphere(float3 cA, float rA, float3 cB, float rB)
{
    float3 off = cB - cA;
    float total = rA + rB;
    float maxD = total + speculativeDistance();
    float d2 = detDot(off, off);
    if (d2 > maxD * maxD)
        return (LocalManifold)0;
    float d = detSqrt(d2);
    float3 n = d2 > TINY ? off * detRcp(d) : float3(0.0, 1.0, 0.0);
    return onePoint(n, 0.5 * (cA + rA * n + cB - rB * n), d - total, 0u);
}

LocalManifold collideCapsuleSphere(float3 a1, float3 a2, float rA, float3 cB, float rB)
{
    float3 closest = closestOnSegment(a1, a2, cB);
    return collideSphereSphere(closest, rA, cB, rB);
}

// --- Uniform narrow-phase for round pairs (spheres & capsules only!) ---
[shader("compute")]
[numthreads(64, 1, 1)]
void narrowRound(uint qi : SV_DispatchThreadID)
{
    if (qi >= min(counters[CTR_ROUND_QUEUE], params.constraintCapacity))
        return;
    uint idA = lists[params.offRoundQueue + 2u * qi];
    uint idB = lists[params.offRoundQueue + 2u * qi + 1u];
    ShapeGeom gA = shapes[idA], gB = shapes[idB];
    ShapeMat mA = shapeMats[idA], mB = shapeMats[idB];
    Body bA = bodies[gA.body], bB = bodies[gB.body];
    if (!mayCollide(gA, mA, bA, gB, mB, bB))
        return;
    if (shapeRankOf(gA.type) < shapeRankOf(gB.type))
    {
        uint tId = idA; idA = idB; idB = tId;
        ShapeGeom tG = gA; gA = gB; gB = tG;
        ShapeMat tM = mA; mA = mB; mB = tM;
        Body tB = bA; bA = bB; bB = tB;
    }
    Xf xf = invMul({ bA.q, bA.p }, { bB.q, bB.p });
    LocalManifold m = (LocalManifold)0;
    if (gA.type == SHAPE_SPHERE && gB.type == SHAPE_SPHERE)
        m = collideSphereSphere(gA.c1, gA.radius, transform(xf, gB.c1), gB.radius);
    else if (gA.type == SHAPE_CAPSULE && gB.type == SHAPE_SPHERE)
        m = collideCapsuleSphere(gA.c1, gA.c2, gA.radius, transform(xf, gB.c1), gB.radius);
    else
        m = collideCapsules(gA.c1, gA.c2, gA.radius, transform(xf, gB.c1), transform(xf, gB.c2), gB.radius);
    if (m.count > 0u)
        emitContact(idA, idB, mA, mB, bA, bB, m);
}

// --- Analytical OBB-Sphere, OBB-Capsule, OBB-OBB SAT + 2D clipping ---

LocalManifold collideBoxSphere(float3 boxC, float3 hA, float4 qBox, float3 sphereC, float rS)
{
    float3 local = invRotate(qBox, sphereC - boxC);
    float3 clamped = clamp(local, -hA, hA);
    float3 delta = local - clamped;
    float d2 = detDot(delta, delta);
    float spec = speculativeDistance();
    if (d2 > (rS + spec) * (rS + spec))
        return (LocalManifold)0;
    float3 nLocal;
    float sep;
    float3 pLocal;
    if (d2 > TINY)
    {
        float d = detSqrt(d2);
        nLocal = delta * detRcp(d);
        sep = d - rS;
        pLocal = clamped + 0.5 * (d - rS) * nLocal;
    }
    else
    {
        float3 dist = hA - abs(local);
        if (dist.x <= dist.y && dist.x <= dist.z)
        {
            nLocal = float3(local.x >= 0.0 ? 1.0 : -1.0, 0.0, 0.0);
            sep = -dist.x - rS;
            pLocal = float3(local.x >= 0.0 ? hA.x : -hA.x, local.y, local.z) - 0.5 * (rS + dist.x) * nLocal;
        }
        else if (dist.y <= dist.z)
        {
            nLocal = float3(0.0, local.y >= 0.0 ? 1.0 : -1.0, 0.0);
            sep = -dist.y - rS;
            pLocal = float3(local.x, local.y >= 0.0 ? hA.y : -hA.y, local.z) - 0.5 * (rS + dist.y) * nLocal;
        }
        else
        {
            nLocal = float3(0.0, 0.0, local.z >= 0.0 ? 1.0 : -1.0);
            sep = -dist.z - rS;
            pLocal = float3(local.x, local.y, local.z >= 0.0 ? hA.z : -hA.z) - 0.5 * (rS + dist.z) * nLocal;
        }
    }
    return onePoint(rotate(qBox, nLocal), boxC + rotate(qBox, pLocal), sep, 0u);
}

LocalManifold collideBoxCapsule(float3 boxC, float3 hA, float4 qBox, float3 c1, float3 c2, float rC)
{
    float3 p1 = invRotate(qBox, c1 - boxC);
    float3 p2 = invRotate(qBox, c2 - boxC);
    float spec = speculativeDistance();
    float3 seg = p2 - p1;
    float segLen2 = detDot(seg, seg);
    if (segLen2 <= TINY)
        return collideBoxSphere(boxC, hA, qBox, c1, rC);
    float bestD2 = DET_FLT_MAX;
    float3 bestBox = float3(0.0, 0.0, 0.0);
    float3 bestCap = 0.5 * (p1 + p2);
    float ts[5] = { 0.0, 0.25, 0.5, 0.75, 1.0 };
    for (uint k = 0u; k < 5u; ++k)
    {
        float3 q = p1 + ts[k] * seg;
        float3 cl = clamp(q, -hA, hA);
        float3 d = q - cl;
        float d2 = detDot(d, d);
        if (d2 < bestD2)
        {
            bestD2 = d2;
            bestBox = cl;
            bestCap = q;
        }
    }
    for (uint r = 0u; r < 3u; ++r)
    {
        float t = saturate(detDiv(detDot(bestBox - p1, seg), segLen2));
        float3 q = p1 + t * seg;
        bestCap = q;
        bestBox = clamp(q, -hA, hA);
    }
    float3 diff = bestCap - bestBox;
    float d2 = detDot(diff, diff);
    if (d2 > (rC + spec) * (rC + spec))
        return (LocalManifold)0;
    float3 d1 = p1 - clamp(p1, -hA, hA);
    float3 d2e = p2 - clamp(p2, -hA, hA);
    float l1 = detDot(d1, d1), l2 = detDot(d2e, d2e);
    if (d2 > TINY && l1 <= (rC + spec) * (rC + spec) && l2 <= (rC + spec) * (rC + spec))
    {
        float dist1 = detSqrt(l1), dist2 = detSqrt(l2);
        if (dist1 > 1.0e-5 && dist2 > 1.0e-5)
        {
            float3 n1 = d1 * detRcp(dist1), n2 = d2e * detRcp(dist2);
            if (detDot(n1, n2) > 0.995)
            {
                float3 nAvg = detSafeNormalize(n1 + n2);
                LocalManifold m = (LocalManifold)0;
                m.normal = rotate(qBox, nAvg);
                m.count = 2u;
                m.position[0] = boxC + rotate(qBox, p1 - 0.5 * (dist1 + rC) * nAvg);
                m.position[1] = boxC + rotate(qBox, p2 - 0.5 * (dist2 + rC) * nAvg);
                m.separation[0] = dist1 - rC;
                m.separation[1] = dist2 - rC;
                m.pair[0] = 0u;
                m.pair[1] = 1u;
                return m;
            }
        }
    }
    return collideBoxSphere(boxC, hA, qBox, boxC + rotate(qBox, bestCap), rC);
}

float3 axisOf(float3 ax, float3 ay, float3 az, uint i)
{
    return i == 0u ? ax : i == 1u ? ay : az;
}
float extOf(float3 h, uint i)
{
    return i == 0u ? h.x : i == 1u ? h.y : h.z;
}

bool closestOfLinesBox(float3 p1, float3 d1, float3 p2, float3 d2, out float3 x1, out float3 x2)
{
    float a11 = detDot(d1, d1), a12 = detDot(d1, d2), a22 = detDot(d2, d2);
    float3 w = p1 - p2;
    float b1 = -detDot(d1, w), b2 = detDot(d2, w);
    float det = a11 * a22 - a12 * a12;
    float s1, s2;
    if (det * det < TINY)
    {
        s1 = detDiv(b1, a11);
        s2 = 0.0;
    }
    else
    {
        float invDet = detRcp(det);
        s1 = (a22 * b1 + a12 * b2) * invDet;
        s2 = (a12 * b1 + a11 * b2) * invDet;
    }
    x1 = p1 + s1 * d1;
    x2 = p2 + s2 * d2;
    return s1 >= 0.0 && s1 <= 1.0 && s2 >= 0.0 && s2 <= 1.0;
}

uint clipPolyToPlane(inout float3 poly[8], inout uint pairs[8], uint count, float3 normal, float offset, uint edgeTag)
{
    if (count == 0u)
        return 0u;
    float3 outP[8];
    uint outPair[8];
    uint outCount = 0u;
    float3 prevP = poly[count - 1u];
    uint prevId = pairs[count - 1u];
    float d1 = detDot(normal, prevP) - offset;
    for (uint i = 0u; i < count; ++i)
    {
        float3 curP = poly[i];
        uint curId = pairs[i];
        float d2 = detDot(normal, curP) - offset;
        if ((d1 <= 0.0) != (d2 <= 0.0) && outCount < 8u)
        {
            float t = detDiv(d1, d1 - d2);
            outP[outCount] = prevP + t * (curP - prevP);
            outPair[outCount] = d1 <= 0.0 ? ((curId & 0xFFFF0000u) | edgeTag) : ((prevId & 0x0000FFFFu) | (edgeTag << 16));
            outCount += 1u;
        }
        if (d2 <= 0.0 && outCount < 8u)
        {
            outP[outCount] = curP;
            outPair[outCount] = curId;
            outCount += 1u;
        }
        prevP = curP;
        prevId = curId;
        d1 = d2;
    }
    for (uint k = 0u; k < outCount; ++k)
    {
        poly[k] = outP[k];
        pairs[k] = outPair[k];
    }
    return outCount;
}

LocalManifold collideBoxes(float3 cA, float3 hA, float4 qA, float3 cB, float3 hB, float4 qB)
{
    LocalManifold none = (LocalManifold)0;
    float spec = speculativeDistance();
    float slop = params.linearSlop;

    float3 aX = rotate(qA, float3(1.0, 0.0, 0.0));
    float3 aY = rotate(qA, float3(0.0, 1.0, 0.0));
    float3 aZ = rotate(qA, float3(0.0, 0.0, 1.0));
    float3 bX = rotate(qB, float3(1.0, 0.0, 0.0));
    float3 bY = rotate(qB, float3(0.0, 1.0, 0.0));
    float3 bZ = rotate(qB, float3(0.0, 0.0, 1.0));

    float3 T = cB - cA;
    float AbsR[3][3];
    float eA[3] = { hA.x, hA.y, hA.z };
    float eB[3] = { hB.x, hB.y, hB.z };

    // Compute AbsR and early-out immediately on A's 3 face axes before computing tB or edge crosses!
    float bestFaceSep = -DET_FLT_MAX;
    uint bestFaceAxis = 0u;
    bool bestOnA = true;
    float bestSign = 1.0;

    for (uint i = 0u; i < 3u; ++i)
    {
        float3 ai = axisOf(aX, aY, aZ, i);
        float a0 = abs(detDot(ai, bX)) + 1.0e-6;
        float a1 = abs(detDot(ai, bY)) + 1.0e-6;
        float a2 = abs(detDot(ai, bZ)) + 1.0e-6;
        AbsR[i][0] = a0;
        AbsR[i][1] = a1;
        AbsR[i][2] = a2;
        float ti = detDot(T, ai);
        float rB = eB[0] * a0 + eB[1] * a1 + eB[2] * a2;
        float sep = abs(ti) - (eA[i] + rB);
        if (sep > spec)
            return none;
        if (sep > bestFaceSep)
        {
            bestFaceSep = sep;
            bestFaceAxis = i;
            bestOnA = true;
            bestSign = ti >= 0.0 ? 1.0 : -1.0;
        }
    }

    // 3 face axes of B (with early-out)
    for (uint j = 0u; j < 3u; ++j)
    {
        float tb = detDot(T, axisOf(bX, bY, bZ, j));
        float rA = eA[0] * AbsR[0][j] + eA[1] * AbsR[1][j] + eA[2] * AbsR[2][j];
        float sep = abs(tb) - (rA + eB[j]);
        if (sep > spec)
            return none;
        if (sep > bestFaceSep + 0.02 * abs(bestFaceSep) + 0.1 * slop)
        {
            bestFaceSep = sep;
            bestFaceAxis = j;
            bestOnA = false;
            bestSign = tb >= 0.0 ? 1.0 : -1.0;
        }
    }

    // 9 edge-edge cross-product axes
    float bestEdgeSep = -DET_FLT_MAX;
    float3 bestEdgeNormal = float3(0.0, 1.0, 0.0);
    uint bestEdgeI = 0u, bestEdgeJ = 0u;
    bool hasEdge = false;
    for (uint i = 0u; i < 3u; ++i)
    {
        uint i1 = (i + 1u) % 3u, i2 = (i + 2u) % 3u;
        float3 ai = axisOf(aX, aY, aZ, i);
        for (uint j = 0u; j < 3u; ++j)
        {
            uint j1 = (j + 1u) % 3u, j2 = (j + 2u) % 3u;
            float3 crossAxis = detCross(ai, axisOf(bX, bY, bZ, j));
            float len2 = detDot(crossAxis, crossAxis);
            if (len2 < 0.0025)
                continue;
            float invLen = detRcp(detSqrt(len2));
            float projT = detDot(T, crossAxis) * invLen;
            float rA = (eA[i1] * AbsR[i2][j] + eA[i2] * AbsR[i1][j]) * invLen;
            float rB = (eB[j1] * AbsR[i][j2] + eB[j2] * AbsR[i][j1]) * invLen;
            float sep = abs(projT) - (rA + rB);
            if (sep > spec)
                return none;
            if (sep > bestEdgeSep)
            {
                bestEdgeSep = sep;
                bestEdgeNormal = (projT >= 0.0 ? 1.0 : -1.0) * (crossAxis * invLen);
                bestEdgeI = i;
                bestEdgeJ = j;
                hasEdge = true;
            }
        }
    }

    float3 refN = bestOnA ? bestSign * axisOf(aX, aY, aZ, bestFaceAxis) : -bestSign * axisOf(bX, bY, bZ, bestFaceAxis);
    float3 refC = bestOnA ? cA : cB;
    float3 incC = bestOnA ? cB : cA;
    float3 refH = bestOnA ? hA : hB;
    float3 incH = bestOnA ? hB : hA;
    float3 refAX = bestOnA ? aX : bX, refAY = bestOnA ? aY : bY, refAZ = bestOnA ? aZ : bZ;
    float3 incAX = bestOnA ? bX : aX, incAY = bestOnA ? bY : aY, incAZ = bestOnA ? bZ : aZ;

    uint uIdx = (bestFaceAxis + 1u) % 3u;
    uint vIdx = (bestFaceAxis + 2u) % 3u;
    float3 refU = axisOf(refAX, refAY, refAZ, uIdx);
    float3 refV = axisOf(refAX, refAY, refAZ, vIdx);
    float refUE = extOf(refH, uIdx);
    float refVE = extOf(refH, vIdx);
    float refNE = extOf(refH, bestFaceAxis);
    float3 refFaceCenter = refC + refN * refNE;

    uint incAxis = 0u;
    float incSign = 1.0;
    float minDot = DET_FLT_MAX;
    for (uint j = 0u; j < 3u; ++j)
    {
        float d = detDot(axisOf(incAX, incAY, incAZ, j), refN);
        if (d < minDot) { minDot = d; incAxis = j; incSign = 1.0; }
        if (-d < minDot) { minDot = -d; incAxis = j; incSign = -1.0; }
    }
    uint iuIdx = (incAxis + 1u) % 3u;
    uint ivIdx = (incAxis + 2u) % 3u;
    float3 incU = axisOf(incAX, incAY, incAZ, iuIdx) * extOf(incH, iuIdx);
    float3 incV = axisOf(incAX, incAY, incAZ, ivIdx) * extOf(incH, ivIdx);
    float3 incCenter = incC + (incSign * extOf(incH, incAxis)) * axisOf(incAX, incAY, incAZ, incAxis);

    uint refFaceTag = (bestFaceAxis << 1u) | (bestSign > 0.0 ? 1u : 0u);
    uint incFaceTag = (incAxis << 1u) | (incSign > 0.0 ? 1u : 0u);
    uint refEdgeBase = refFaceTag << 3u;
    uint incEdgeBase = incFaceTag << 3u;

    float3 poly[8];
    uint pairs[8];
    poly[0] = incCenter - incU - incV; pairs[0] = makePair(1u, incEdgeBase | 0u, 1u, incEdgeBase | 1u);
    poly[1] = incCenter + incU - incV; pairs[1] = makePair(1u, incEdgeBase | 1u, 1u, incEdgeBase | 2u);
    poly[2] = incCenter + incU + incV; pairs[2] = makePair(1u, incEdgeBase | 2u, 1u, incEdgeBase | 3u);
    poly[3] = incCenter - incU + incV; pairs[3] = makePair(1u, incEdgeBase | 3u, 1u, incEdgeBase | 0u);
    uint count = 4u;

    count = clipPolyToPlane(poly, pairs, count, refU, detDot(refU, refFaceCenter) + refUE, refEdgeBase | 0u);
    count = clipPolyToPlane(poly, pairs, count, -refU, -detDot(refU, refFaceCenter) + refUE, refEdgeBase | 1u);
    count = clipPolyToPlane(poly, pairs, count, refV, detDot(refV, refFaceCenter) + refVE, refEdgeBase | 2u);
    count = clipPolyToPlane(poly, pairs, count, -refV, -detDot(refV, refFaceCenter) + refVE, refEdgeBase | 3u);

    // Compact surviving points in-place (avoids extra keptP[8] array on stack).
    float refOffset = detDot(refN, refFaceCenter);
    float seps[8];
    uint keptCount = 0u;
    float clipSep = DET_FLT_MAX;
    for (uint k = 0u; k < count; ++k)
    {
        float s = detDot(refN, poly[k]) - refOffset;
        if (s <= spec)
        {
            seps[keptCount] = s;
            poly[keptCount] = poly[k] - 0.5 * s * refN;
            pairs[keptCount] = bestOnA ? pairs[k] : flipPair(pairs[k]);
            clipSep = min(clipSep, s);
            keptCount += 1u;
        }
    }

    // Defer edge-vs-face decision until after face clipping (Box3D convex_manifold.c rule).
    if (hasEdge && ((keptCount == 0u && bestEdgeSep > bestFaceSep) ||
                    (keptCount > 0u && bestEdgeSep > clipSep + slop)))
    {
        float3 pA = cA;
        float3 pB = cB;
        for (uint i = 0u; i < 3u; ++i)
        {
            if (i != bestEdgeI)
            {
                float3 ai = axisOf(aX, aY, aZ, i);
                pA += (detDot(ai, bestEdgeNormal) >= 0.0 ? eA[i] : -eA[i]) * ai;
            }
            if (i != bestEdgeJ)
            {
                float3 bi = axisOf(bX, bY, bZ, i);
                pB += (detDot(bi, bestEdgeNormal) <= 0.0 ? eB[i] : -eB[i]) * bi;
            }
        }
        float3 dirA = axisOf(aX, aY, aZ, bestEdgeI);
        float3 dirB = axisOf(bX, bY, bZ, bestEdgeJ);
        float3 x1, x2;
        if (closestOfLinesBox(pA - eA[bestEdgeI] * dirA, 2.0 * eA[bestEdgeI] * dirA,
                              pB - eB[bestEdgeJ] * dirB, 2.0 * eB[bestEdgeJ] * dirB, x1, x2))
        {
            return onePoint(bestEdgeNormal, 0.5 * (x1 + x2), detDot(bestEdgeNormal, x2 - x1),
                            makePair(0u, 0x80u | bestEdgeI, 1u, 0x80u | bestEdgeJ));
        }
    }
    if (keptCount == 0u)
        return none;

    LocalManifold m = none;
    m.normal = bestOnA ? refN : -refN;
    if (keptCount <= 4u)
    {
        m.count = keptCount;
        for (uint k = 0u; k < keptCount; ++k)
        {
            m.position[k] = poly[k];
            m.separation[k] = seps[k];
            m.pair[k] = pairs[k];
        }
        return m;
    }

    // Box3D anti-flicker quad reduction (search tie-breaker + 0.95 hysteresis bias).
    float tolerance = spec * spec;
    const float bias = 0.95;
    float3 search;
    if (abs(refN.x) > 0.5)
        search = float3(0.67 * refN.y - 0.42 * refN.z, -0.67 * refN.x, 0.42 * refN.x);
    else if (abs(refN.y) > 0.5)
        search = float3(0.67 * refN.y, -0.67 * refN.x - 0.42 * refN.z, 0.42 * refN.y);
    else
        search = float3(0.67 * refN.z, -0.42 * refN.z, -0.67 * refN.x + 0.42 * refN.y);
    search = detSafeNormalize(search);

    float3 pa = float3(0.0, 0.0, 0.0), pb = float3(0.0, 0.0, 0.0), pc = float3(0.0, 0.0, 0.0);
    float turn = 1.0;
    uint rem = keptCount;
    for (uint step = 0u; step < 4u; ++step)
    {
        int best = -1;
        float bestScore = step == 0u ? -DET_FLT_MAX : step == 1u ? 0.0 : tolerance;
        float bestArea = 0.0;
        for (uint k = 0u; k < rem; ++k)
        {
            float3 x = poly[k];
            float sep = seps[k];
            float score, area = 0.0;
            if (step == 0u)
            {
                score = -sep + detDot(search, x);
            }
            else if (step == 1u)
            {
                float3 d = x - pa;
                d -= detDot(d, refN) * refN;
                float depth = max(0.0, -sep);
                score = detDot(d, d) + 4.0 * depth * depth;
            }
            else if (step == 2u)
            {
                area = detDot(refN, detCross(pb - pa, x - pa));
                score = abs(area);
            }
            else
            {
                float u1 = turn * detDot(refN, detCross(x - pa, pb - pa));
                float u2 = turn * detDot(refN, detCross(x - pb, pc - pb));
                float u3 = turn * detDot(refN, detCross(x - pc, pa - pc));
                score = max(u1, max(u2, u3));
            }
            if (bias * score > bestScore)
            {
                bestScore = score;
                best = int(k);
                bestArea = area;
            }
        }
        if (best < 0 || (step == 1u && bestScore < tolerance))
            break;
        uint bi = uint(best);
        m.position[step] = poly[bi];
        m.separation[step] = seps[bi];
        m.pair[step] = pairs[bi];
        m.count = step + 1u;
        if (step == 0u)
            pa = poly[bi];
        else if (step == 1u)
            pb = poly[bi];
        else
        {
            pc = poly[bi];
            turn = bestArea < 0.0 ? -1.0 : 1.0;
        }
        rem -= 1u;
        poly[bi] = poly[rem];
        seps[bi] = seps[rem];
        pairs[bi] = pairs[rem];
    }
    return m;
}

// --- Uniform narrow-phase for box pairs (Box-Sphere, Box-Capsule, Box-Box) ---
[shader("compute")]
[numthreads(64, 1, 1)]
void narrowBox(uint qi : SV_DispatchThreadID)
{
    if (qi >= min(counters[CTR_BOX_QUEUE], params.constraintCapacity))
        return;
    uint idA = lists[params.offBoxQueue + 2u * qi];
    uint idB = lists[params.offBoxQueue + 2u * qi + 1u];
    ShapeGeom gA = shapes[idA], gB = shapes[idB];
    ShapeMat mA = shapeMats[idA], mB = shapeMats[idB];
    Body bA = bodies[gA.body], bB = bodies[gB.body];
    if (!mayCollide(gA, mA, bA, gB, mB, bB))
        return;
    if (shapeRankOf(gA.type) < shapeRankOf(gB.type))
    {
        uint tId = idA; idA = idB; idB = tId;
        ShapeGeom tG = gA; gA = gB; gB = tG;
        ShapeMat tM = mA; mA = mB; mB = tM;
        Body tB = bA; bA = bB; bB = tB;
    }
    Xf xf = invMul({ bA.q, bA.p }, { bB.q, bB.p });
    LocalManifold m = (LocalManifold)0;
    if (gB.type == SHAPE_SPHERE)
        m = collideBoxSphere(gA.boxCenter, gA.halfExtents, gA.q, transform(xf, gB.c1), gB.radius);
    else if (gB.type == SHAPE_CAPSULE)
        m = collideBoxCapsule(gA.boxCenter, gA.halfExtents, gA.q, transform(xf, gB.c1), transform(xf, gB.c2), gB.radius);
    else
        m = collideBoxes(gA.boxCenter, gA.halfExtents, gA.q,
                         transform(xf, gB.boxCenter), gB.halfExtents, mulQuat(xf.q, gB.q));
    if (m.count > 0u)
        emitContact(idA, idB, mA, mB, bA, bB, m);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void writeBroadArgs()
{
    uint activeGroups = (counters[CTR_ACTIVE] + 63u) / 64u;
    uint needFrozenRebuild = (counters[CTR_FROZEN_CHANGED] > 0u || push.a != 0u) ? 1u : 0u;
    writeDispatchArgs(dispatchArgs, ARGS_ACTIVE, activeGroups);
    writeDispatchArgs(dispatchArgs, ARGS_TILES, counters[CTR_TILES]);
    writeDispatchArgs(dispatchArgs, ARGS_ROUND_QUEUE, (min(counters[CTR_ROUND_QUEUE], params.constraintCapacity) + 63u) / 64u);
    writeDispatchArgs(dispatchArgs, ARGS_BOX_QUEUE, (min(counters[CTR_BOX_QUEUE], params.constraintCapacity) + 63u) / 64u);
    writeDispatchArgs(dispatchArgs, ARGS_HULL_QUEUE, (min(counters[CTR_HULL_QUEUE], params.constraintCapacity) + 63u) / 64u);
    writeDispatchArgs(dispatchArgs, ARGS_LARGE, counters[CTR_LARGE] > 0u ? push.count : 0u);
    writeDispatchArgs(dispatchArgs, ARGS_FROZEN_CELLS, needFrozenRebuild != 0u ? push.start : 0u);
    writeDispatchArgs(dispatchArgs, ARGS_FROZEN_SHAPES, needFrozenRebuild != 0u ? push.count : 0u);
    writeDispatchArgs(dispatchArgs, ARGS_FROZEN_BROAD, counters[CTR_FROZEN] > 0u ? activeGroups : 0u);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void writeSolveArgs()
{
    writeDispatchArgs(dispatchArgs, ARGS_BOUNDARY, (min(counters[CTR_BOUNDARY], params.constraintCapacity) + 63u) / 64u);
    writeDispatchArgs(dispatchArgs, ARGS_BOUNCY, (min(counters[CTR_BOUNCY], params.constraintCapacity) + 63u) / 64u);
    writeDispatchArgs(dispatchArgs, ARGS_INTRA_RAW, (min(counters[CTR_INTRA_RAW], params.constraintCapacity) + 63u) / 64u);
    writeDispatchArgs(dispatchArgs, ARGS_CONSTRAINTS, (min(counters[CTR_CONSTRAINTS], params.constraintCapacity) + 63u) / 64u);
}
