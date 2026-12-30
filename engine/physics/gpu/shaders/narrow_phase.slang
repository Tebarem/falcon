// Slim narrow-phase overflow pass for arbitrary convex hulls (SHAPE_HULL) pushed to hullQueue[]
// by broad_narrow.slang. Spheres, capsules, and OBB boxes never enter this pass.
// Ported to 100% deterministic math (det_math.slang).
#include "contact_emit.slang"
#include "hulls.slang"

float3 closestOnSegHull(float3 a, float3 b, float3 q)
{
    float3 ab = b - a;
    float alpha = detDot(ab, q - a);
    if (alpha <= 0.0)
        return a;
    float d = detDot(ab, ab);
    return alpha > d ? b : a + detDiv(alpha, d) * ab;
}

bool closestOfLinesHull(float3 p1, float3 d1, float3 p2, float3 d2, out float3 x1, out float3 x2)
{
    float a11 = detDot(d1, d1), a12 = -detDot(d1, d2), a22 = -detDot(d2, d2);
    float3 w = p1 - p2;
    float b1 = -detDot(d1, w), b2 = -detDot(d2, w);
    float det = a11 * a22 + a12 * a12;
    float s1, s2;
    if (det * det < TINY)
    {
        s1 = detDiv(b1, a11);
        s2 = 0.0;
    }
    else
    {
        float invDet = detRcp(det);
        s1 = (a22 * b1 - a12 * b2) * invDet;
        s2 = (a11 * b2 + a12 * b1) * invDet;
    }
    x1 = p1 + s1 * d1;
    x2 = p2 + s2 * d2;
    return s1 >= 0.0 && s1 <= 1.0 && s2 >= 0.0 && s2 <= 1.0;
}

// Generic point-cloud GJK distance between a hull and up to 8 points (round shape or OBB corners).
float hullPointsDistance(Hull h, float3 b[8], uint bCount, out float3 pointA, out float3 pointB, out float3 normal)
{
    Simplex s;
    s.v[0] = simplexVertex(hullPoint(h, 0u), 0u, b[0], 0u);
    s.v[1] = s.v[0];
    s.v[2] = s.v[0];
    s.v[3] = s.v[0];
    s.count = 1u;
    Simplex backup = s;
    float distance2 = FLT_MAX;
    normal = float3(0.0, 0.0, 0.0);
    bool overlap = false;

    for (uint iter = 0u; iter < 32u; ++iter)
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
        {
            overlap = true;
            break;
        }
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
        float3 dir;
        if (s.count == 1u)
            dir = -s.v[0].w;
        else if (s.count == 2u)
        {
            float3 ab = s.v[1].w - s.v[0].w;
            dir = detCross(detCross(ab, -s.v[0].w), ab);
        }
        else
        {
            float3 n = detCross(s.v[1].w - s.v[0].w, s.v[2].w - s.v[0].w);
            dir = detDot(n, s.v[0].w) < 0.0 ? n : -n;
        }
        if (detDot(dir, dir) < TINY)
        {
            overlap = true;
            break;
        }
        normal = -dir;
        uint indexA = supportVertex(h, -dir);
        uint indexB = 0u;
        float bestB = -FLT_MAX;
        for (uint j = 0u; j < bCount; ++j)
        {
            float d = detDot(dir, b[j]);
            if (d > bestB)
            {
                bestB = d;
                indexB = j;
            }
        }
        backup = s;
        bool dup = false;
        for (uint k = 0u; k < s.count; ++k)
            dup = dup || (s.v[k].indexA == indexA && s.v[k].indexB == indexB);
        if (dup)
            break;
        s.v[s.count] = simplexVertex(hullPoint(h, indexA), indexA, b[indexB], indexB);
        s.count += 1u;
    }
    pointA = float3(0.0, 0.0, 0.0);
    pointB = float3(0.0, 0.0, 0.0);
    for (uint i = 0u; i < s.count; ++i)
    {
        pointA += s.v[i].weight * s.v[i].wA;
        pointB += s.v[i].weight * s.v[i].wB;
    }
    if (overlap && s.count == 4u)
        pointB = pointA;
    normal = detSafeNormalize(normal);
    if (overlap || detDot(normal, normal) < 0.5)
    {
        normal = float3(0.0, 0.0, 0.0);
        return 0.0;
    }
    return detLength(pointB - pointA);
}

struct ClipVertexH
{
    float3 position;
    float separation;
    uint pair;
};

uint clipSegH(inout ClipVertexH s[2], float3 normal, float offset)
{
    ClipVertexH v1 = s[0], v2 = s[1];
    float d1 = detDot(normal, v1.position) - offset, d2 = detDot(normal, v2.position) - offset;
    uint count = 0u;
    if (d1 <= 0.0)
        s[count++] = v1;
    if (d2 <= 0.0)
        s[count++] = v2;
    if (d1 * d2 < 0.0)
    {
        float t = detDiv(d1, d1 - d2);
        s[count].position = (1.0 - t) * v1.position + t * v2.position;
        s[count].separation = 0.0;
        s[count].pair = d1 > 0.0 ? v1.pair : v2.pair;
        count += 1u;
    }
    return count;
}

uint clipSegmentToFace(inout ClipVertexH s[2], Hull h, uint face)
{
    float3 fn = hullPlane(h, face).xyz;
    uint first = faceEdge(h, face);
    uint at = first;
    for (uint guard = 0u; guard < 128u; ++guard)
    {
        HalfEdge e = halfEdge(h, at);
        float3 v1 = hullPoint(h, e.origin);
        float3 v2 = hullPoint(h, halfEdge(h, e.next).origin);
        float3 side = detCross(detSafeNormalize(v2 - v1), fn);
        if (clipSegH(s, side, detDot(side, v1)) < 2u)
            return 0u;
        at = e.next;
        if (at == first)
            break;
    }
    return 2u;
}

LocalManifold collideHullSphere(Hull h, float3 center, float radius)
{
    float3 b[8] = { center, center, center, center, center, center, center, center };
    float3 pA, pB, normal;
    float dist = hullPointsDistance(h, b, 1u, pA, pB, normal);
    if (dist > radius + speculativeDistance())
        return (LocalManifold)0;
    float sep = dist;
    if (dist > 100.0 * FLT_EPS)
    {
        normal = detSafeNormalize(pB - pA);
    }
    else
    {
        sep = -FLT_MAX;
        for (uint i = 0u; i < h.faceCount; ++i)
        {
            float4 pl = hullPlane(h, i);
            float d = detDot(pl.xyz, center) - pl.w;
            if (d > sep)
            {
                sep = d;
                normal = pl.xyz;
            }
        }
    }
    float3 cA = center - detDot(center - pA, normal) * normal;
    float3 cB = center - radius * normal;
    return onePoint(normal, 0.5 * (cA + cB), sep - radius, 0u);
}

LocalManifold collideHullCapsule(Hull h, float3 c1, float3 c2, float radius)
{
    float spec = speculativeDistance();
    float3 b[8] = { c1, c2, c1, c1, c1, c1, c1, c1 };
    float3 pA, pB, delta;
    float dist = hullPointsDistance(h, b, 2u, pA, pB, delta);
    if (dist > radius + spec)
        return (LocalManifold)0;
    if (dist > 100.0 * FLT_EPS)
    {
        uint face = supportFace(h, delta);
        if (abs(detDot(hullPlane(h, face).xyz, delta)) > 0.998)
        {
            ClipVertexH s[2];
            s[0] = { c1, 0.0, 0u };
            s[1] = { c2, 0.0, makePair(0u, 1u, 0u, 1u) };
            if (clipSegmentToFace(s, h, face) == 2u)
            {
                float4 pl = hullPlane(h, face);
                float d1 = detDot(pl.xyz, s[0].position) - pl.w;
                float d2 = detDot(pl.xyz, s[1].position) - pl.w;
                if (d1 <= radius + spec || d2 <= radius + spec)
                {
                    LocalManifold m = (LocalManifold)0;
                    m.normal = pl.xyz;
                    m.count = 2u;
                    m.position[0] = s[0].position - 0.5 * (d1 + radius) * pl.xyz;
                    m.position[1] = s[1].position - 0.5 * (d2 + radius) * pl.xyz;
                    m.separation[0] = d1 - radius;
                    m.separation[1] = d2 - radius;
                    m.pair[0] = s[0].pair;
                    m.pair[1] = s[1].pair;
                    return m;
                }
            }
        }
        return onePoint(delta, 0.5 * (pA - radius * delta + pB), dist - radius, 0u);
    }
    // Deep fallback: best face
    uint bestFace = 0u;
    float faceSep = -FLT_MAX;
    for (uint i = 0u; i < h.faceCount; ++i)
    {
        float4 pl = hullPlane(h, i);
        float d = min(detDot(pl.xyz, c1), detDot(pl.xyz, c2)) - pl.w;
        if (d > faceSep)
        {
            faceSep = d;
            bestFace = i;
        }
    }
    if (faceSep > radius)
        return (LocalManifold)0;
    float4 pl = hullPlane(h, bestFace);
    return onePoint(pl.xyz, 0.5 * (c1 + c2) - 0.5 * (faceSep + radius) * pl.xyz, faceSep - radius, bestFace);
}

// Generic SAT for Hull vs Hull (faces + edges + polygon clipping).
struct PolyH
{
    ClipVertexH v[16];
    uint count;
};

uint incidentFaceH(Hull h, float3 refNormal, uint vertex)
{
    float3 origin = hullPoint(h, vertex);
    uint first = vertexEdge(h, vertex);
    uint at = first, best = first;
    float bestProj = FLT_MAX;
    for (uint guard = 0u; guard < 128u; ++guard)
    {
        HalfEdge twin = halfEdge(h, at ^ 1u);
        float proj = abs(detDot(detSafeNormalize(hullPoint(h, twin.origin) - origin), refNormal));
        if (proj < bestProj)
        {
            best = at;
            bestProj = proj;
        }
        at = twin.next;
        if (at == first)
            break;
    }
    uint f1 = halfEdge(h, best).face, f2 = halfEdge(h, best ^ 1u).face;
    return detDot(hullPlane(h, f1).xyz, refNormal) < detDot(hullPlane(h, f2).xyz, refNormal) ? f1 : f2;
}

LocalManifold reducePointsH(PolyH p, float3 normal)
{
    LocalManifold m = (LocalManifold)0;
    m.normal = normal;
    if (p.count <= 4u)
    {
        m.count = p.count;
        for (uint i = 0u; i < p.count; ++i)
        {
            m.position[i] = p.v[i].position;
            m.separation[i] = p.v[i].separation;
            m.pair[i] = p.v[i].pair;
        }
        return m;
    }
    uint chosen = 0u;
    for (uint step = 0u; step < 4u; ++step)
    {
        uint best = 0u;
        float bestScore = -DET_FLT_MAX;
        for (uint i = 0u; i < p.count; ++i)
        {
            if ((chosen & (1u << i)) != 0u)
                continue;
            float score = step == 0u ? -p.v[i].separation
                                     : detDot(p.v[i].position - m.position[0], p.v[i].position - m.position[0]) -
                                           2.0 * p.v[i].separation;
            if (score > bestScore)
            {
                bestScore = score;
                best = i;
            }
        }
        chosen |= (1u << best);
        m.position[step] = p.v[best].position;
        m.separation[step] = p.v[best].separation;
        m.pair[step] = p.v[best].pair;
    }
    m.count = 4u;
    return m;
}

struct FaceQueryH
{
    float sep;
    uint face, vertex;
};

FaceQueryH queryFacesH(Hull ref, Hull inc, Xf xf)
{
    FaceQueryH best = { -FLT_MAX, 0u, 0u };
    for (uint i = 0u; i < ref.faceCount; ++i)
    {
        float4 pl = hullPlane(ref, i);
        float3 n = invRotate(xf.q, pl.xyz);
        float offset = pl.w - detDot(pl.xyz, xf.p);
        if (detDot(n, inc.center) - offset - inc.innerRadius <= best.sep)
            continue;
        uint vertex = 0u;
        float lowest = FLT_MAX;
        for (uint k = 0u; k < inc.pointCount; ++k)
        {
            float d = detDot(n, hullPoint(inc, k));
            if (d < lowest)
            {
                lowest = d;
                vertex = k;
            }
        }
        if (lowest - offset > best.sep)
        {
            best.sep = lowest - offset;
            best.face = i;
            best.vertex = vertex;
            if (best.sep > speculativeDistance())
                break;
        }
    }
    return best;
}

LocalManifold faceClipH(Hull a, Hull b, Xf xf, uint refFace, uint vertexB, bool flip)
{
    float4 pl = hullPlane(a, refFace);
    uint incFace = incidentFaceH(b, invRotate(xf.q, pl.xyz), vertexB);
    PolyH p;
    p.count = 0u;
    uint first = faceEdge(b, incFace);
    uint at = first;
    do
    {
        uint next = halfEdge(b, at).next;
        ClipVertexH v;
        v.position = transform(xf, hullPoint(b, halfEdge(b, next).origin));
        v.separation = detDot(pl.xyz, v.position) - pl.w;
        v.pair = makePair(1u, at, 1u, next);
        p.v[p.count++] = v;
        at = next;
    } while (at != first && p.count < 16u);

    first = faceEdge(a, refFace);
    at = first;
    for (uint guard = 0u; guard < 128u; ++guard)
    {
        HalfEdge e = halfEdge(a, at);
        float3 v1 = hullPoint(a, e.origin);
        float3 v2 = hullPoint(a, halfEdge(a, e.next).origin);
        float3 side = detCross(detSafeNormalize(v2 - v1), pl.xyz);
        float off = detDot(side, v1);
        PolyH clipped;
        clipped.count = 0u;
        if (p.count == 0u)
            return (LocalManifold)0;
        ClipVertexH prev = p.v[p.count - 1u];
        float d1 = detDot(side, prev.position) - off;
        for (uint i = 0u; i < p.count; ++i)
        {
            ClipVertexH cur = p.v[i];
            float d2 = detDot(side, cur.position) - off;
            if ((d1 <= 0.0) != (d2 <= 0.0) && clipped.count < 16u)
            {
                ClipVertexH v;
                v.position = prev.position + detDiv(d1, d1 - d2) * (cur.position - prev.position);
                v.separation = detDot(pl.xyz, v.position) - pl.w;
                v.pair = d1 <= 0.0 ? ((cur.pair & 0xFFFF0000u) | at) : ((prev.pair & 0xFFFFu) | (at << 16));
                clipped.v[clipped.count++] = v;
            }
            if (d2 <= 0.0 && clipped.count < 16u)
                clipped.v[clipped.count++] = cur;
            prev = cur;
            d1 = d2;
        }
        p = clipped;
        if (p.count < 3u)
            return (LocalManifold)0;
        at = e.next;
        if (at == first)
            break;
    }

    float deepest = FLT_MAX;
    for (uint i = 0u; i < p.count; ++i)
    {
        deepest = min(deepest, p.v[i].separation);
        p.v[i].position -= 0.5 * p.v[i].separation * pl.xyz;
        if (flip)
            p.v[i].pair = flipPair(p.v[i].pair);
    }
    if (deepest >= speculativeDistance())
        return (LocalManifold)0;
    return reducePointsH(p, pl.xyz);
}

LocalManifold collideHullHull(Hull a, Hull b, Xf xf)
{
    float spec = speculativeDistance();
    FaceQueryH fA = queryFacesH(a, b, xf);
    if (fA.sep > spec)
        return (LocalManifold)0;
    FaceQueryH fB = queryFacesH(b, a, invert(xf));
    if (fB.sep > spec)
        return (LocalManifold)0;
    if (fA.sep >= fB.sep)
        return faceClipH(a, b, xf, fA.face, fA.vertex, false);
    LocalManifold m = faceClipH(b, a, invert(xf), fB.face, fB.vertex, true);
    if (m.count > 0u)
    {
        m.normal = -rotate(xf.q, m.normal);
        for (uint i = 0u; i < m.count; ++i)
            m.position[i] = transform(xf, m.position[i]);
    }
    return m;
}

// Hull vs analytical OBB (reuses hullPointsDistance + face normal push for clean support).
LocalManifold collideHullBox(Hull h, float3 boxC, float3 hB, float4 qB)
{
    float3 corners[8];
    for (uint i = 0u; i < 8u; ++i)
    {
        float3 s = float3((i & 1u) != 0u ? hB.x : -hB.x,
                          (i & 2u) != 0u ? hB.y : -hB.y,
                          (i & 4u) != 0u ? hB.z : -hB.z);
        corners[i] = boxC + rotate(qB, s);
    }
    float3 pA, pB, normal;
    float dist = hullPointsDistance(h, corners, 8u, pA, pB, normal);
    if (dist > speculativeDistance())
        return (LocalManifold)0;
    if (dist <= 100.0 * FLT_EPS)
    {
        // Best face of hull against box corners
        uint bestFace = 0u;
        float bestSep = -FLT_MAX;
        for (uint i = 0u; i < h.faceCount; ++i)
        {
            float4 pl = hullPlane(h, i);
            float minD = FLT_MAX;
            for (uint c = 0u; c < 8u; ++c)
                minD = min(minD, detDot(pl.xyz, corners[c]) - pl.w);
            if (minD > bestSep)
            {
                bestSep = minD;
                bestFace = i;
            }
        }
        float4 pl = hullPlane(h, bestFace);
        LocalManifold m = (LocalManifold)0;
        m.normal = pl.xyz;
        for (uint c = 0u; c < 8u && m.count < 4u; ++c)
        {
            float d = detDot(pl.xyz, corners[c]) - pl.w;
            if (d <= speculativeDistance())
            {
                m.position[m.count] = corners[c] - 0.5 * d * pl.xyz;
                m.separation[m.count] = d;
                m.pair[m.count] = makePair(0u, bestFace, 1u, c);
                m.count += 1u;
            }
        }
        return m;
    }
    return onePoint(normal, 0.5 * (pA + pB), dist, 0u);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void collideHullQueue(uint i : SV_DispatchThreadID)
{
    if (i >= min(counters[CTR_HULL_QUEUE], params.constraintCapacity))
        return;
    uint idA = lists[params.offHullQueue + 2u * i];
    uint idB = lists[params.offHullQueue + 2u * i + 1u];
    ShapeGeom gA = shapes[idA], gB = shapes[idB];
    ShapeMat mA = shapeMats[idA], mB = shapeMats[idB];
    Body bA = bodies[gA.body], bB = bodies[gB.body];
    Xf xf = invMul({ bA.q, bA.p }, { bB.q, bB.p });
    Hull hA = loadHull(gA.hull);

    LocalManifold m = (LocalManifold)0;
    if (gB.type == SHAPE_SPHERE)
        m = collideHullSphere(hA, transform(xf, gB.c1), gB.radius);
    else if (gB.type == SHAPE_CAPSULE)
        m = collideHullCapsule(hA, transform(xf, gB.c1), transform(xf, gB.c2), gB.radius);
    else if (gB.type == SHAPE_BOX)
        m = collideHullBox(hA, transform(xf, gB.boxCenter), gB.halfExtents, mulQuat(xf.q, gB.q));
    else
        m = collideHullHull(hA, loadHull(gB.hull), xf);

    if (m.count > 0u)
        emitContact(idA, idB, mA, mB, bA, bB, m);
}
