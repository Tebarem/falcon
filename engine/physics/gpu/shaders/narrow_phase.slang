// Box3D's narrow phase for convex shapes on the GPU (b3CollideTask, convex_manifold.c, distance.c).
// cullContacts goes through the contacts: those whose bodies hardly moved keep their manifold, and the rest
// go in a list by the kind of their shapes. Each list then has its own dispatch. Work is done in shape A's
// space.
#include "hulls.slang"

[[vk::binding(13, 0)]] RWStructuredBuffer<uint> dispatchArgs : register(u13);

[shader("compute")]
[numthreads(64, 1, 1)]
void cullContacts(uint id : SV_DispatchThreadID)
{
    if (id >= pool[POOL_HIGH])
        return;
    Contact c = contacts[id];
    if ((c.flags & CONTACT_ALIVE) == 0)
        return;

    // (what lies still is as it was)
    uint stillA = lists[LIST_UNREST * params.listStride + c.bodyA], stillB = lists[LIST_UNREST * params.listStride + c.bodyB];
    if ((stillA & stillB & IS_STILL) != 0 && ((stillA | stillB) & IS_FROZEN) != 0)
        return;

    Body a = bodies[c.bodyA], b = bodies[c.bodyB];
    ContactState s = contactStates[id];
    // Nobody kept the colors at a frozen body apart: they are given out again. And its impulses start from nothing: those
    // against what was frozen too are of when it froze, the others of now. What presses on a chip from above and below is
    // many times its weight, and has to cancel out: it was thrown away with what they differed by.
    if (((stillA | stillB) & THAWED) != 0)
    {
        s.flags &= ~STATE_COLOR;
        contactStates[id].flags = s.flags;
        manifolds[id].normalImpulse = 0;
        manifolds[id].frictionImpulse = 0;
        manifolds[id].twistImpulse = 0;
        manifolds[id].rollingImpulse = 0;
    }
    Xf xf = invMul({ a.q, a.p }, { b.q, b.p });

    // Contact recycling: see b3CollideTask.
    bool touching = (s.flags & STATE_TOUCHING) != 0;
    float tolerance = touching ? params.recycleDistance : min(params.recycleDistance, speculativeDistance());
    if (((a.flags | b.flags) & BODY_FAST) == 0 && params.recycleDistance > 0 && (s.flags & STATE_VALID) != 0 &&
        (c.flags & CONTACT_RECYCLE) != 0)
    {
        float angleA = dot(a.q, s.cachedRotationA), angleB = dot(b.q, s.cachedRotationB);
        float angular = min(angleA * angleA, angleB * angleB);
        float3 moved = xf.p - s.cachedRelativeP;
        float distance2 = dot(moved, moved);
        if (angular > 0.99240388 && distance2 < tolerance * tolerance)
        {
            float slack = tolerance - sqrt(distance2);
            float4 qr = invMulQuat(s.cachedRelativeQ, xf.q);
            float3 arc = modifiedCross(abs(qr.xyz), max(a.maxExtent, b.maxExtent));
            if (4 * dot(arc, arc) < slack * slack)
            {
                contactStates[id].flags = s.flags | STATE_RECYCLED;
                if (touching)
                    noteTouching(id);
                return;
            }
        }
    }

    // Shapes known to be apart don't touch until they have moved as far.
    float3 shift = xf.p - s.cachedRelativeP;
    float room = s.gap - speculativeDistance() - length(shift);
    if (!touching && (s.flags & STATE_VALID) != 0 && room > 0)
    {
        float4 turn = invMulQuat(s.cachedRelativeQ, xf.q);
        float reach = length(b.maxExtent) + length(b.center - b.p);
        if (2 * length(turn.xyz) * reach < room)
        {
            contactStates[id].flags = s.flags | STATE_RECYCLED;
            return;
        }
    }

    s.cachedRotationA = a.q;
    s.cachedRotationB = b.q;
    s.cachedRelativeQ = xf.q;
    s.cachedRelativeP = xf.p;
    s.flags = (s.flags & (STATE_TOUCHING | STATE_COLOR | STATE_WITHIN)) | STATE_VALID;
    contactStates[id] = s;

    uint list = (c.flags >> CONTACT_QUEUE_SHIFT) & 3;
    uint slot;
    InterlockedAdd(counters[list], 1, slot);
    lists[list * params.listStride + slot] = id;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void writeNarrowPhaseArgs()
{
    for (uint q = 0; q < NARROW_PHASE_COUNT; ++q)
    {
        dispatchArgs[4 * q] = (counters[q] + 63) / 64;
        dispatchArgs[4 * q + 1] = 1;
        dispatchArgs[4 * q + 2] = 1;
        dispatchArgs[4 * q + 3] = 0;
    }
}

// --- manifolds ---

// (set by those that find the shapes apart: how far)
static float foundGap = 0;

// (in shape A's space, at most four points)
struct LocalManifold
{
    float3 normal;
    uint count;
    float3 position[4];
    float separation[4];
    uint pair[4];
};

uint makePair(uint owner1, uint index1, uint owner2, uint index2)
{
    return (owner1 << 24) | (index1 << 16) | (owner2 << 8) | index2;
}
// (the same feature whichever hull has the reference face)
uint flipPair(uint p)
{
    uint owner1 = p >> 24, index1 = (p >> 16) & 255, owner2 = (p >> 8) & 255, index2 = p & 255;
    return makePair(1 - owner2, index2, 1 - owner1, index1);
}

LocalManifold onePoint(float3 normal, float3 position, float separation, uint pair)
{
    LocalManifold m = (LocalManifold)0;
    m.normal = normal;
    m.count = 1;
    m.position[0] = position;
    m.separation[0] = separation;
    m.pair[0] = pair;
    return m;
}

// The new manifold goes in the contact's place, with the impulses of the points it had before.
void finishContact(uint id, Contact c, LocalManifold m)
{
    uint flags = contactStates[id].flags;
    bool wasTouching = (flags & STATE_TOUCHING) != 0;
    if (m.count == 0)
    {
        contactStates[id].gap = foundGap;
        if (wasTouching)
        {
            manifolds[id].pointCount = 0;
            contactStates[id].flags = flags & ~(STATE_TOUCHING | STATE_COLOR | STATE_WITHIN);
            loosen(c.bodyA);
            loosen(c.bodyB);
        }
        return;
    }

    noteTouching(id);
    float4 qA = contactStates[id].cachedRotationA;
    // (anchors are from the centers of mass)
    float3 fromA = bodies[c.bodyA].p - bodies[c.bodyA].center;
    float3 fromB = bodies[c.bodyA].p - bodies[c.bodyB].center;
    uint oldCount = wasTouching ? manifolds[id].pointCount : 0;
    uint4 oldFeature = 0;
    float4 oldImpulse = 0;
    for (uint j = 0; j < oldCount; ++j)
    {
        oldFeature[j] = manifolds[id].points[j].featureId;
        oldImpulse[j] = manifolds[id].normalImpulse[j];
    }

    manifolds[id].normal = rotate(qA, m.normal);
    manifolds[id].pointCount = m.count;
    manifolds[id].offset = fromB - fromA;
    float4 impulse = 0;
    uint claimed = 0;
    for (uint i = 0; i < m.count; ++i)
    {
        ManifoldPoint p;
        p.anchorA = rotate(qA, m.position[i]) + fromA;
        p.separation = m.separation[i];
        p.baseSeparation = m.separation[i];
        p.featureId = m.pair[i];
        for (uint j = 0; j < oldCount; ++j)
            if (oldFeature[j] == p.featureId && (claimed & (1u << j)) == 0)
            {
                impulse[i] = oldImpulse[j];
                claimed |= 1u << j;
                break;
            }
        manifolds[id].points[i] = p;
    }
    manifolds[id].normalImpulse = impulse;
    manifolds[id].totalNormalImpulse = 0;
    manifolds[id].normalVelocity = 0;
    if (!wasTouching)
    {
        manifolds[id].twistImpulse = 0;
        manifolds[id].frictionImpulse = 0;
        manifolds[id].rollingImpulse = 0;
        contactStates[id].flags = flags | STATE_TOUCHING;
    }
}

Xf relativePose(uint id)
{
    return { contactStates[id].cachedRelativeQ, contactStates[id].cachedRelativeP };
}

// --- segments ---

float3 closestOnSegment(float3 a, float3 b, float3 q)
{
    float3 ab = b - a;
    float alpha = dot(ab, q - a);
    if (alpha <= 0)
        return a;
    float d = dot(ab, ab);
    return alpha > d ? b : a + (alpha / d) * ab;
}

void closestOfSegments(float3 p1, float3 q1, float3 p2, float3 q2, out float3 x1, out float3 x2)
{
    float3 d1 = q1 - p1, d2 = q2 - p2, r = p1 - p2;
    float a = dot(d1, d1), b = dot(d1, d2), c = dot(d1, r), e = dot(d2, d2), f = dot(d2, r);
    float s1 = 0, s2 = 0;
    bool small1 = a < 100 * FLT_EPS, small2 = e < 100 * FLT_EPS;
    if (small1 && !small2)
        s2 = saturate(f / e);
    else if (small2 && !small1)
        s1 = saturate(-c / a);
    else if (!small1)
    {
        float denominator = a * e - b * b;
        s1 = denominator > TINY ? saturate((b * f - c * e) / denominator) : 0;
        s2 = (b * s1 + f) / e;
        if (s2 < 0)
        {
            s1 = saturate(-c / a);
            s2 = 0;
        }
        else if (s2 > 1)
        {
            s1 = saturate((b - c) / a);
            s2 = 1;
        }
    }
    x1 = p1 + s1 * d1;
    x2 = p2 + s2 * d2;
}

// (whether the lines' closest points are on the segments)
bool closestOfLines(float3 p1, float3 d1, float3 p2, float3 d2, out float3 x1, out float3 x2)
{
    float a11 = dot(d1, d1), a12 = -dot(d1, d2), a22 = -dot(d2, d2);
    float3 w = p1 - p2;
    float b1 = -dot(d1, w), b2 = -dot(d2, w);
    float det = a11 * a22 + a12 * a12;
    float s1, s2;
    if (det * det < TINY)
    {
        s1 = b1 / a11;
        s2 = 0;
    }
    else
    {
        s1 = (a22 * b1 - a12 * b2) / det;
        s2 = (a11 * b2 + a12 * b1) / det;
    }
    x1 = p1 + s1 * d1;
    x2 = p2 + s2 * d2;
    return s1 >= 0 && s1 <= 1 && s2 >= 0 && s2 <= 1;
}

struct ClipVertex
{
    float3 position;
    float separation;
    uint pair;
};

// (the count left: 2 or less)
uint clipSegment(inout ClipVertex s[2], float3 normal, float offset)
{
    ClipVertex v1 = s[0], v2 = s[1];
    float d1 = dot(normal, v1.position) - offset, d2 = dot(normal, v2.position) - offset;
    uint count = 0;
    if (d1 <= 0)
        s[count++] = v1;
    if (d2 <= 0)
        s[count++] = v2;
    if (d1 * d2 < 0)
    {
        float t = d1 / (d1 - d2);
        s[count].position = (1 - t) * v1.position + t * v2.position;
        s[count].separation = 0;
        s[count].pair = d1 > 0 ? v1.pair : v2.pair;
        ++count;
    }
    return count;
}

void capsuleSegment(float3 c1, float3 c2, out ClipVertex s[2])
{
    s[0].position = c1;
    s[0].separation = 0;
    s[0].pair = 0;
    s[1].position = c2;
    s[1].separation = 0;
    s[1].pair = makePair(0, 1, 0, 1);
}

// --- round shapes ---

LocalManifold collideCapsules(float3 a1, float3 a2, float rA, float3 b1, float3 b2, float rB)
{
    LocalManifold none = (LocalManifold)0;
    float radius = rA + rB;
    float maxDistance = radius + speculativeDistance();
    float minDistance = 0.01 * params.linearSlop;
    float3 x1, x2;
    closestOfSegments(a1, a2, b1, b2, x1, x2);
    float3 offset = x2 - x1;
    float distance2 = dot(offset, offset);
    if (distance2 > maxDistance * maxDistance)
    {
        foundGap = sqrt(distance2) - radius;
        return none;
    }
    if (distance2 < minDistance * minDistance)
        return none;
    float lengthA = length(a2 - a1), lengthB = length(b2 - b1);
    if (lengthA < params.linearSlop || lengthB < params.linearSlop)
        return none;
    float3 edgeA = (a2 - a1) / lengthA, edgeB = (b2 - b1) / lengthB;
    float3 axis = cross(edgeA, edgeB);
    if (dot(axis, axis) < 0.05 * 0.05)
    {
        // Nearly parallel: two points, B clipped to A's ends.
        ClipVertex s[2];
        capsuleSegment(b1, b2, s);
        uint count = clipSegment(s, -edgeA, -dot(edgeA, a1));
        if (count == 2)
            count = clipSegment(s, edgeA, dot(edgeA, a2));
        if (count == 2)
        {
            float3 c1 = closestOnSegment(a1, a2, s[0].position), c2 = closestOnSegment(a1, a2, s[1].position);
            float d1 = length(c1 - s[0].position), d2 = length(c2 - s[1].position);
            if (d1 <= radius && d2 <= radius)
            {
                if (d1 < minDistance || d2 < minDistance)
                    return none;
                float3 n1 = (s[0].position - c1) / d1, n2 = (s[1].position - c2) / d2;
                LocalManifold m = none;
                m.normal = safeNormalize(n1 + n2);
                m.count = 2;
                m.position[0] = 0.5 * (s[0].position + rA * n1 + c1 - rB * m.normal);
                m.position[1] = 0.5 * (s[1].position + rA * n2 + c2 - rB * m.normal);
                m.separation[0] = d1 - radius;
                m.separation[1] = d2 - radius;
                m.pair[0] = s[0].pair;
                m.pair[1] = s[1].pair;
                return m;
            }
        }
    }
    float distance = sqrt(distance2);
    float3 normal = offset / distance;
    return onePoint(normal, 0.5 * (x1 + rA * normal + x2 - rB * normal), distance - radius, 0);
}

// (spheres are capsules of no length here)
[shader("compute")]
[numthreads(64, 1, 1)]
void collideRound(uint i : SV_DispatchThreadID)
{
    if (i >= counters[LIST_ROUND])
        return;
    uint id = lists[LIST_ROUND * params.listStride + i];
    Contact c = contacts[id];
    Shape a = shapes[c.shapeA], b = shapes[c.shapeB];
    Xf xf = relativePose(id);
    float3 b1 = transform(xf, b.c1), b2 = transform(xf, b.c2);

    LocalManifold m = (LocalManifold)0;
    if (a.type == SHAPE_CAPSULE && b.type == SHAPE_CAPSULE)
    {
        m = collideCapsules(a.c1, a.c2, a.radius, b1, b2, b.radius);
    }
    else
    {
        // (shape A is the capsule, if one is)
        float3 closest = a.type == SHAPE_CAPSULE ? closestOnSegment(a.c1, a.c2, b1) : a.c1;
        float3 offset = b1 - closest;
        float total = a.radius + b.radius;
        float maxDistance = total + speculativeDistance();
        float distance2 = dot(offset, offset);
        if (distance2 <= maxDistance * maxDistance)
        {
            float distance = sqrt(distance2);
            float3 normal = distance2 > TINY ? offset / distance : float3(0, 1, 0);
            m = onePoint(normal, 0.5 * (closest + a.radius * normal + b1 - b.radius * normal), distance - total, 0);
        }
        else
        {
            foundGap = sqrt(distance2) - total;
        }
    }
    finishContact(id, c, m);
}

// --- a hull and a round shape (GJK) ---

// The distance between a hull and a segment (or a point), 0 when they overlap.
float hullDistance(Hull h, float3 b[2], uint bCount, uint seed, out float3 pointA, out float3 pointB, out float3 normal)
{
    Simplex s;
    s.v[0] = simplexVertex(hullPoint(h, seed), seed, b[0], 0);
    s.v[1] = s.v[0];
    s.v[2] = s.v[0];
    s.v[3] = s.v[0];
    s.count = 1;
    Simplex backup = s;
    float distance2 = FLT_MAX;
    normal = 0;
    bool overlap = false;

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
        {
            overlap = true;
            break;
        }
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
        {
            overlap = true;
            break;
        }
        normal = -direction;

        uint indexA = supportVertex(h, -direction);
        uint indexB = bCount == 2 && dot(direction, b[1] - b[0]) > 0 ? 1 : 0;
        backup = s;
        bool duplicate = false;
        for (uint k = 0; k < s.count; ++k)
            duplicate = duplicate || (s.v[k].indexA == indexA && s.v[k].indexB == indexB);
        if (duplicate)
            break;
        s.v[s.count] = simplexVertex(hullPoint(h, indexA), indexA, b[indexB], indexB);
        s.count += 1;
    }

    pointA = 0;
    pointB = 0;
    for (uint i = 0; i < s.count; ++i)
    {
        pointA += s.v[i].weight * s.v[i].wA;
        pointB += s.v[i].weight * s.v[i].wB;
    }
    if (overlap && s.count == 4)
        pointB = pointA;
    normal = safeNormalize(normal);
    if (overlap || dot(normal, normal) < 0.5)
    {
        normal = 0;
        return 0;
    }
    return length(pointB - pointA);
}

// A face's side planes against a segment.
uint clipSegmentToFace(inout ClipVertex s[2], Hull h, uint face)
{
    float3 faceNormal = hullPlane(h, face).xyz;
    uint first = faceEdge(h, face);
    uint at = first;
    for (uint guard = 0; guard < 128; ++guard)
    {
        HalfEdge e = halfEdge(h, at);
        float3 v1 = hullPoint(h, e.origin);
        float3 v2 = hullPoint(h, halfEdge(h, e.next).origin);
        float3 side = cross(safeNormalize(v2 - v1), faceNormal);
        if (clipSegment(s, side, dot(side, v1)) < 2)
            return 0;
        at = e.next;
        if (at == first)
            break;
    }
    return 2;
}

// The capsule along a face, both its ends clipped to it.
LocalManifold hullFaceAndCapsule(Hull h, uint face, float3 c1, float3 c2, float radius, float limit)
{
    LocalManifold m = (LocalManifold)0;
    ClipVertex s[2];
    capsuleSegment(c1, c2, s);
    if (clipSegmentToFace(s, h, face) < 2)
        return m;
    float4 plane = hullPlane(h, face);
    float d1 = dot(plane.xyz, s[0].position) - plane.w, d2 = dot(plane.xyz, s[1].position) - plane.w;
    if (d1 > limit && d2 > limit)
        return m;
    m.normal = plane.xyz;
    m.count = 2;
    m.position[0] = s[0].position - 0.5 * (d1 + radius) * plane.xyz;
    m.position[1] = s[1].position - 0.5 * (d2 + radius) * plane.xyz;
    m.separation[0] = d1 - radius;
    m.separation[1] = d2 - radius;
    m.pair[0] = s[0].pair;
    m.pair[1] = s[1].pair;
    return m;
}

LocalManifold collideHullAndSphere(Hull h, float3 center, float radius)
{
    float3 b[2] = { center, center };
    float3 pA, pB, normal;
    float distance = hullDistance(h, b, 1, 0, pA, pB, normal);
    if (distance > radius + speculativeDistance())
    {
        foundGap = distance - radius;
        return (LocalManifold)0;
    }
    float separation = distance;
    if (distance > 100 * FLT_EPS)
    {
        normal = safeNormalize(pB - pA);
    }
    else
    {
        // The center is inside: out through the nearest face.
        separation = -FLT_MAX;
        for (uint i = 0; i < h.faceCount; ++i)
        {
            float4 plane = hullPlane(h, i);
            float d = dot(plane.xyz, center) - plane.w;
            if (d > separation)
            {
                separation = d;
                normal = plane.xyz;
            }
        }
    }
    float3 cA = center - dot(center - pA, normal) * normal;
    float3 cB = center - radius * normal;
    return onePoint(normal, 0.5 * (cA + cB), separation - radius, 0);
}

LocalManifold collideHullAndCapsule(Hull h, float3 c1, float3 c2, float radius)
{
    float speculative = speculativeDistance();
    float3 b[2] = { c1, c2 };
    float3 pA, pB, delta;
    float distance = hullDistance(h, b, 2, 0, pA, pB, delta);
    if (distance > radius + speculative)
    {
        foundGap = distance - radius;
        return (LocalManifold)0;
    }
    if (distance > 100 * FLT_EPS)
    {
        uint face = supportFace(h, delta);
        if (abs(dot(hullPlane(h, face).xyz, delta)) > 0.998)
        {
            LocalManifold m = hullFaceAndCapsule(h, face, c1, c2, radius, radius + speculative);
            if (m.count == 2)
                return m;
        }
        return onePoint(delta, 0.5 * (pA - radius * delta + pB), distance - radius, 0);
    }

    // Deep: the best of the faces and the edges.
    uint bestFace = 0;
    float faceSeparation = -FLT_MAX;
    for (uint i = 0; i < h.faceCount; ++i)
    {
        float4 plane = hullPlane(h, i);
        float d = min(dot(plane.xyz, c1), dot(plane.xyz, c2)) - plane.w;
        if (d > faceSeparation)
        {
            faceSeparation = d;
            bestFace = i;
        }
    }
    if (faceSeparation > radius)
        return (LocalManifold)0;

    float3 e = c2 - c1;
    float3 edgeNormal = 0;
    float edgeSeparation = -FLT_MAX;
    uint bestEdge = 0;
    for (uint i = 0; i < h.edgeCount / 2; ++i)
    {
        FullEdge f = fullEdge(h, i);
        float cba = dot(f.normal0, e), dba = dot(f.normal1, e);
        if (cba * dba >= 0 || max(cba * cba, dba * dba) < 0.005 * 0.005 * dot(e, e))
            continue;
        float3 axis = safeNormalize(lerp(f.normal0, f.normal1, cba / (cba - dba)));
        float d = dot(axis, c2 - (f.point + f.direction));
        if (d > edgeSeparation)
        {
            edgeSeparation = d;
            edgeNormal = axis;
            bestEdge = i;
        }
    }
    if (edgeSeparation > radius)
        return (LocalManifold)0;

    LocalManifold m = hullFaceAndCapsule(h, bestFace, c1, c2, radius, speculative);
    float faceBest = m.count == 2 ? min(m.separation[0], m.separation[1]) : faceSeparation - radius;
    if (edgeSeparation == -FLT_MAX)
        return m;
    if (m.count == 0 || edgeSeparation - radius > faceBest + params.linearSlop)
    {
        FullEdge f = fullEdge(h, bestEdge);
        float3 x1, x2;
        if (closestOfLines(f.point, f.direction, c1, e, x1, x2))
            return onePoint(edgeNormal, 0.5 * (x1 - radius * edgeNormal + x2), dot(edgeNormal, x2 - x1) - radius,
                            makePair(0, 0, 1, 2 * bestEdge));
    }
    return m;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void collideHullAndRound(uint i : SV_DispatchThreadID)
{
    if (i >= counters[LIST_HULL_ROUND])
        return;
    uint id = lists[LIST_HULL_ROUND * params.listStride + i];
    Contact c = contacts[id];
    Shape b = shapes[c.shapeB];
    Hull h = loadHull(shapes[c.shapeA].hull);
    Xf xf = relativePose(id);
    float3 c1 = transform(xf, b.c1);
    LocalManifold m;
    if (b.type == SHAPE_SPHERE)
        m = collideHullAndSphere(h, c1, b.radius);
    else
        m = collideHullAndCapsule(h, c1, transform(xf, b.c2), b.radius);
    finishContact(id, c, m);
}

// --- hulls against each other (separating axes, clipping) ---

static const uint AXIS_NONE = 0;
static const uint AXIS_FACE_A = 2;
static const uint AXIS_FACE_B = 3;
static const uint AXIS_EDGES = 4;

struct SatCache
{
    float separation;
    uint type;
    uint indexA, indexB;
};

struct Polygon<let N : int>
{
    ClipVertex v[N];
    uint count;
};

uint incidentFace(Hull h, float3 refNormal, uint vertex)
{
    float3 origin = hullPoint(h, vertex);
    uint first = vertexEdge(h, vertex);
    uint at = first;
    uint best = first;
    float bestProjection = FLT_MAX;
    for (uint guard = 0; guard < 128; ++guard)
    {
        HalfEdge twin = halfEdge(h, at ^ 1);
        float projection = abs(dot(safeNormalize(hullPoint(h, twin.origin) - origin), refNormal));
        if (projection < bestProjection)
        {
            best = at;
            bestProjection = projection;
        }
        at = twin.next;
        if (at == first)
            break;
    }
    uint face1 = halfEdge(h, best).face, face2 = halfEdge(h, best ^ 1).face;
    return dot(hullPlane(h, face1).xyz, refNormal) < dot(hullPlane(h, face2).xyz, refNormal) ? face1 : face2;
}

// Four points of many: a deep one, the farthest from it, then the ones that add the most area.
LocalManifold reducePoints<let N : int>(Polygon<N> p, float3 normal)
{
    LocalManifold m = (LocalManifold)0;
    m.normal = normal;
    uint count = p.count;
    if (count <= 4)
    {
        for (uint i = 0; i < count; ++i)
        {
            m.position[i] = p.v[i].position;
            m.separation[i] = p.v[i].separation;
            m.pair[i] = p.v[i].pair;
        }
        m.count = count;
        return m;
    }

    float speculative = speculativeDistance();
    float tolerance = speculative * speculative;
    const float bias = 0.95;  // (a pecking order: no flicker between points that score alike)
    float3 search;
    if (abs(normal.x) > 0.5)
        search = float3(0.67 * normal.y - 0.42 * normal.z, -0.67 * normal.x, 0.42 * normal.x);
    else if (abs(normal.y) > 0.5)
        search = float3(0.67 * normal.y, -0.67 * normal.x - 0.42 * normal.z, 0.42 * normal.y);
    else
        search = float3(0.67 * normal.z, -0.42 * normal.z, -0.67 * normal.x + 0.42 * normal.y);
    search = normalize(search);

    float3 a = 0, b = 0, c = 0;
    float turn = 1;
    for (uint step = 0; step < 4; ++step)
    {
        int best = -1;
        float bestScore = step == 0 ? -FLT_MAX : step == 1 ? 0 : tolerance;
        float bestArea = 0;
        for (uint i = 0; i < count; ++i)
        {
            float3 x = p.v[i].position;
            float separation = p.v[i].separation;
            float score, area = 0;
            if (step == 0)
            {
                if (separation > speculative)
                    continue;
                score = -separation + dot(search, x);
            }
            else if (step == 1)
            {
                float3 d = x - a;
                d -= dot(d, normal) * normal;
                float depth = max(0, -separation);
                score = dot(d, d) + 4 * depth * depth;
            }
            else if (step == 2)
            {
                area = dot(normal, cross(b - a, x - a));
                score = abs(area);
            }
            else
            {
                float u1 = turn * dot(normal, cross(x - a, b - a));
                float u2 = turn * dot(normal, cross(x - b, c - b));
                float u3 = turn * dot(normal, cross(x - c, a - c));
                score = max(u1, max(u2, u3));
            }
            if (bias * score > bestScore)
            {
                bestScore = score;
                best = int(i);
                bestArea = area;
            }
        }
        if (best < 0 || (step == 1 && bestScore < tolerance))
            break;
        ClipVertex v = p.v[best];
        m.position[step] = v.position;
        m.separation[step] = v.separation;
        m.pair[step] = v.pair;
        m.count = step + 1;
        if (step == 0)
            a = v.position;
        else if (step == 1)
            b = v.position;
        else
        {
            c = v.position;
            turn = bestArea < 0 ? -1 : 1;
        }
        p.v[best] = p.v[count - 1];
        count -= 1;
    }
    return m;
}

// Hull B's incident face clipped to a face of A (in A's space).
LocalManifold faceContact<let N : int>(Hull a, Hull b, Xf xf, uint refFace, uint vertexB, out SatCache cache)
{
    LocalManifold none = (LocalManifold)0;
    cache = (SatCache)0;
    float4 plane = hullPlane(a, refFace);
    uint face = incidentFace(b, invRotate(xf.q, plane.xyz), vertexB);

    Polygon<N> p;
    p.count = 0;
    uint first = faceEdge(b, face);
    uint at = first;
    do
    {
        uint next = halfEdge(b, at).next;
        ClipVertex v;
        v.position = transform(xf, hullPoint(b, halfEdge(b, next).origin));
        v.separation = dot(plane.xyz, v.position) - plane.w;
        v.pair = makePair(1, at, 1, next);
        p.v[p.count++] = v;
        at = next;
    } while (at != first && p.count < N);

    first = faceEdge(a, refFace);
    at = first;
    for (uint guard = 0; guard < 128; ++guard)
    {
        HalfEdge e = halfEdge(a, at);
        float3 v1 = hullPoint(a, e.origin);
        float3 v2 = hullPoint(a, halfEdge(a, e.next).origin);
        float3 side = cross(safeNormalize(v2 - v1), plane.xyz);
        float offset = dot(side, v1);

        // (most planes clip nothing: only then is the polygon made again)
        uint inFront = 0;
        for (uint i = 0; i < p.count; ++i)
            inFront += dot(side, p.v[i].position) > offset ? 1 : 0;
        if (inFront == p.count)
            return none;
        if (inFront > 0)
        {
            Polygon<N> clipped;
            clipped.count = 0;
            ClipVertex prev = p.v[p.count - 1];
            float d1 = dot(side, prev.position) - offset;
            for (uint i = 0; i < p.count; ++i)
            {
                ClipVertex cur = p.v[i];
                float d2 = dot(side, cur.position) - offset;
                if ((d1 <= 0) != (d2 <= 0) && clipped.count < N)
                {
                    ClipVertex v;
                    v.position = prev.position + (d1 / (d1 - d2)) * (cur.position - prev.position);
                    v.separation = dot(plane.xyz, v.position) - plane.w;
                    // (going out: the outgoing edge is the reference's, coming in: the incoming one)
                    v.pair = d1 <= 0 ? (cur.pair & 0xffff0000) | at : (prev.pair & 0xffff) | (at << 16);
                    clipped.v[clipped.count++] = v;
                }
                if (d2 <= 0 && clipped.count < N)
                    clipped.v[clipped.count++] = cur;
                prev = cur;
                d1 = d2;
            }
            p = clipped;
            if (p.count < 3)
                return none;
        }
        at = e.next;
        if (at == first)
            break;
    }

    float deepest = FLT_MAX;
    for (uint i = 0; i < p.count; ++i)
    {
        deepest = min(deepest, p.v[i].separation);
        // (halfway: the same place whichever hull has the reference face)
        p.v[i].position -= 0.5 * p.v[i].separation * plane.xyz;
    }
    if (deepest >= speculativeDistance())
        return none;
    cache.separation = deepest;
    cache.type = AXIS_FACE_A;
    cache.indexA = refFace;
    cache.indexB = vertexB;
    return reducePoints<N>(p, plane.xyz);
}

LocalManifold edgeContact(Hull a, Hull b, Xf xf, uint edgeA, uint edgeB, float3 normal, out SatCache cache)
{
    cache = (SatCache)0;
    FullEdge eA = fullEdge(a, edgeA / 2), eB = fullEdge(b, edgeB / 2);
    float3 x1, x2;
    if (!closestOfLines(eA.point, eA.direction, transform(xf, eB.point), rotate(xf.q, eB.direction), x1, x2))
        return (LocalManifold)0;
    cache.separation = dot(normal, x2 - x1);
    cache.type = AXIS_EDGES;
    cache.indexA = edgeA;
    cache.indexB = edgeB;
    return onePoint(normal, 0.5 * (x1 + x2), cache.separation, makePair(0, edgeA, 1, edgeB));
}

// The reference face on B: done in B's space, then brought back.
LocalManifold faceContactOf<let N : int>(bool onA, Hull a, Hull b, Xf xf, uint face, uint vertex, out SatCache cache)
{
    // (one call for both: the two would be twice the code)
    Hull ref = a, inc = b;
    Xf pose = xf;
    if (!onA)
    {
        ref = b;
        inc = a;
        pose = invert(xf);
    }
    LocalManifold m = faceContact<N>(ref, inc, pose, face, vertex, cache);
    if (!onA && cache.type != AXIS_NONE)
    {
        m.normal = -rotate(xf.q, m.normal);
        for (uint i = 0; i < m.count; ++i)
        {
            m.position[i] = transform(xf, m.position[i]);
            m.pair[i] = flipPair(m.pair[i]);
        }
        cache.type = AXIS_FACE_B;
        cache.indexA = vertex;
        cache.indexB = face;
    }
    return m;
}

struct FaceQuery
{
    float separation;
    uint face, vertex;
};
// The face of ref that inc is farthest in front of (or the first that parts them).
FaceQuery queryFaces(Hull ref, Hull inc, Xf xf)
{
    FaceQuery best = { -FLT_MAX, 0, 0 };
    for (uint i = 0; i < ref.faceCount; ++i)
    {
        float4 plane = hullPlane(ref, i);
        float3 n = invRotate(xf.q, plane.xyz);
        float offset = plane.w - dot(plane.xyz, xf.p);
        // (its center and its largest inner sphere say which faces can't be the best)
        if (dot(n, inc.center) - offset - inc.innerRadius <= best.separation)
            continue;
        uint vertex = 0;
        float lowest = FLT_MAX;
        for (uint k = 0; k < inc.pointCount; ++k)
        {
            float d = dot(n, hullPoint(inc, k));
            if (d < lowest)
            {
                lowest = d;
                vertex = k;
            }
        }
        if (lowest - offset > best.separation)
        {
            best.separation = lowest - offset;
            best.face = i;
            best.vertex = vertex;
            if (best.separation > speculativeDistance())
                break;
        }
    }
    return best;
}

// Whether an axis between an edge's two faces could part the hulls by more than the faces do: how far the
// other's center is in front, at most, less its inner sphere.
bool edgeCanBeat(FullEdge e, float3 center, float innerRadius, float threshold)
{
    float3 to = center - e.point;
    float c1 = dot(e.normal0, to), c2 = dot(e.normal1, to);
    float c = dot(e.normal0, e.normal1);
    float most = max(c1, c2);
    if (c1 > c * c2 && c2 > c * c1)
        most = sqrt(max(0, (c1 * c1 + c2 * c2 - 2 * c * c1 * c2) / max(1 - c * c, 1e-6)));
    // (a little slack for the rounding)
    return most * 1.0001 + 0.1 * params.linearSlop - innerRadius > threshold;
}

struct EdgeQuery
{
    float separation;
    uint edgeA, edgeB;
    float3 normal;
    bool found;
};
EdgeQuery queryEdges(Hull a, Hull b, Xf xf, float threshold)
{
    EdgeQuery best = { -FLT_MAX, 0, 0, 0, false };
    float3 centerB = transform(xf, b.center), centerA = invTransform(xf, a.center);
    float eps = -params.linearSlop * params.linearSlop;

    uint4 candidates = 0;  // (of A's edges)
    uint countA = a.edgeCount / 2, countB = b.edgeCount / 2;
    for (uint i = 0; i < countA; ++i)
        if (edgeCanBeat(fullEdge(a, i), centerB, b.innerRadius, threshold))
            candidates[i / 32] |= 1u << (i & 31);
    if (all(candidates == 0))
        return best;

    for (uint j = 0; j < countB; ++j)
    {
        FullEdge eB = fullEdge(b, j);
        if (!edgeCanBeat(eB, centerA, a.innerRadius, threshold))
            continue;
        float3 C = -rotate(xf.q, eB.normal0), D = -rotate(xf.q, eB.normal1);
        float3 pB = transform(xf, eB.point);
        float3 dB = -rotate(xf.q, eB.direction);
        for (uint word = 0; word < 4; ++word)
        {
            uint bits = candidates[word];
            while (bits != 0)
            {
                uint i = 32 * word + firstbitlow(bits);
                bits &= bits - 1;
                FullEdge eA = fullEdge(a, i);
                // (whether the edges' arcs cross on the Gauss map)
                float cba = dot(C, eA.direction), dba = dot(D, eA.direction);
                float adc = dot(eA.normal0, dB), bdc = dot(eA.normal1, dB);
                if (cba * dba >= eps || adc * bdc >= eps || cba * bdc >= eps ||
                    max(cba * cba, dba * dba) <= 0.005 * 0.005 * dot(eA.direction, eA.direction))
                    continue;
                float3 n = normalize(C - (cba / (dba - cba)) * (D - C));
                float separation = dot(n, pB - eA.point);
                if (separation > best.separation)
                {
                    best = { separation, 2 * i, 2 * j, n, true };
                    if (separation > speculativeDistance())
                        return best;
                }
            }
        }
    }
    return best;
}

LocalManifold collideHulls<let N : int>(Hull a, Hull b, Xf xf, inout SatCache cache)
{
    LocalManifold none = (LocalManifold)0;
    float speculative = speculativeDistance();
    float slop = params.linearSlop;

    // What parted or touched them last time likely still does.
    if (cache.type == AXIS_FACE_A || cache.type == AXIS_FACE_B)
    {
        bool onA = cache.type == AXIS_FACE_A;
        uint face, vertex;
        float separation;
        if (onA)
        {
            face = cache.indexA;
            float4 plane = hullPlane(a, face);
            vertex = supportVertex(b, -invRotate(xf.q, plane.xyz));
            separation = dot(plane.xyz, transform(xf, hullPoint(b, vertex))) - plane.w;
        }
        else
        {
            face = cache.indexB;
            float4 plane = hullPlane(b, face);
            vertex = supportVertex(a, -rotate(xf.q, plane.xyz));
            separation = dot(plane.xyz, invTransform(xf, hullPoint(a, vertex))) - plane.w;
        }
        foundGap = separation;
        if (separation >= speculative)
            return none;
        SatCache found;
        LocalManifold m = faceContactOf<N>(onA, a, b, xf, face, vertex, found);
        // (the cache itself stays as it was: the drift from it is what ends its use)
        if (found.type != AXIS_NONE && abs(cache.separation - found.separation) < slop)
            return m;
    }
    else if (cache.type == AXIS_EDGES)
    {
        FullEdge eA = fullEdge(a, cache.indexA / 2), eB = fullEdge(b, cache.indexB / 2);
        float3 dB = rotate(xf.q, eB.direction);
        float3 uB = rotate(xf.q, eB.normal0), vB = rotate(xf.q, eB.normal1);
        float cba = dot(uB, eA.direction), dba = dot(vB, eA.direction);
        float adc = -dot(eA.normal0, dB), bdc = -dot(eA.normal1, dB);
        if (cba * dba < 0 && adc * bdc < 0 && cba * bdc > 0 &&
            max(cba * cba, dba * dba) >= 0.005 * 0.005 * dot(eA.direction, eA.direction))
        {
            float3 axis = safeNormalize(lerp(uB, vB, cba / (cba - dba)));
            float separation = dot(axis, eA.point - transform(xf, eB.point));
            foundGap = separation;
            if (separation > speculative)
                return none;
            SatCache found;
            LocalManifold m = edgeContact(a, b, xf, cache.indexA, cache.indexB, -axis, found);
            if (found.type != AXIS_NONE && abs(cache.separation - found.separation) < slop)
                return m;
        }
    }

    cache = (SatCache)0;
    FaceQuery faceA = queryFaces(a, b, xf);
    foundGap = max(foundGap, faceA.separation);
    if (faceA.separation > speculative)
    {
        cache = { faceA.separation, AXIS_FACE_A, faceA.face, faceA.vertex };
        return none;
    }
    FaceQuery faceB = queryFaces(b, a, invert(xf));
    foundGap = max(foundGap, faceB.separation);
    if (faceB.separation > speculative)
    {
        cache = { faceB.separation, AXIS_FACE_B, faceB.vertex, faceB.face };
        return none;
    }
    float faceSeparation = max(faceA.separation, faceB.separation);
    EdgeQuery edges = queryEdges(a, b, xf, faceSeparation);
    if (edges.found && edges.separation > speculative)
    {
        foundGap = edges.separation;
        cache = { edges.separation, AXIS_EDGES, edges.edgeA, edges.edgeB };
        return none;
    }

    bool onA = faceA.separation > faceB.separation;
    FaceQuery best = faceA;
    if (!onA)
        best = faceB;
    LocalManifold m = faceContactOf<N>(onA, a, b, xf, best.face, best.vertex, cache);

    // (a face contact can be empty when its axis isn't the best one)
    if (edges.found && ((m.count == 0 && edges.separation > faceSeparation) ||
                        edges.separation > cache.separation + slop))
    {
        SatCache found;
        LocalManifold e = edgeContact(a, b, xf, edges.edgeA, edges.edgeB, edges.normal, found);
        if (e.count == 1)
        {
            cache = found;
            return e;
        }
    }
    return m;
}

void collideHullContact<let N : int>(uint id)
{
    Contact c = contacts[id];
    Hull a = loadHull(shapes[c.shapeA].hull), b = loadHull(shapes[c.shapeB].hull);
    SatCache cache = { contactStates[id].cacheSeparation, contactStates[id].cacheType,
                       contactStates[id].cacheFeatures & 0xFFFF, contactStates[id].cacheFeatures >> 16 };
    LocalManifold m = collideHulls<N>(a, b, relativePose(id), cache);
    contactStates[id].cacheSeparation = cache.separation;
    contactStates[id].cacheType = cache.type;
    contactStates[id].cacheFeatures = cache.indexA | (cache.indexB << 16);
    finishContact(id, c, m);
}

// (faces of up to 8 corners: a clipped one has at most 16)
[shader("compute")]
[numthreads(64, 1, 1)]
void collideHullPairs(uint i : SV_DispatchThreadID)
{
    if (i < counters[LIST_HULLS])
        collideHullContact<16>(lists[LIST_HULLS * params.listStride + i]);
}
[shader("compute")]
[numthreads(64, 1, 1)]
void collideLargeHullPairs(uint i : SV_DispatchThreadID)
{
    if (i < counters[LIST_LARGE_HULLS])
        collideHullContact<64>(lists[LIST_LARGE_HULLS * params.listStride + i]);
}
