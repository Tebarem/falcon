// Hulls as gpu_world.c's packHull leaves them, and the simplexes with which distances to them are found.
#pragma once
#include "physics_types.slang"

struct Hull
{
    float3 center;
    float innerRadius;
    uint points, planes, edges, faces, fullEdges;  // (where they start)
    uint pointCount, faceCount, edgeCount;         // (half-edges)
};

Hull loadHull(uint at)
{
    uint4 a = hullData[at], b = hullData[at + 1];
    Hull h;
    h.center = asfloat(a.xyz);
    h.innerRadius = asfloat(a.w);
    h.pointCount = b.x;
    h.faceCount = b.y;
    h.edgeCount = b.z;
    h.points = at + 2;
    h.planes = h.points + h.pointCount;
    h.fullEdges = h.planes + h.faceCount;
    h.edges = h.fullEdges + 3 * (h.edgeCount / 2);
    h.faces = h.edges + (h.edgeCount + 3) / 4;
    return h;
}
float3 hullPoint(Hull h, uint i)
{
    return asfloat(hullData[h.points + i].xyz);
}
uint vertexEdge(Hull h, uint i)
{
    return hullData[h.points + i].w;
}
float4 hullPlane(Hull h, uint i)
{
    return asfloat(hullData[h.planes + i]);
}
uint faceEdge(Hull h, uint i)
{
    uint word = hullData[h.faces + i / 16][(i / 4) & 3];
    return (word >> (8 * (i & 3))) & 255;
}

struct HalfEdge
{
    uint next, origin, face;
};
HalfEdge halfEdge(Hull h, uint i)
{
    uint word = hullData[h.edges + i / 4][i & 3];
    return { word & 255, (word >> 8) & 255, (word >> 16) & 255 };
}

// (a pair of half-edges with what's around it)
struct FullEdge
{
    float3 point;      // the first half-edge's origin
    float3 direction;  // to the second's (not normalized)
    float3 normal0, normal1;
};
FullEdge fullEdge(Hull h, uint i)
{
    float4 a = asfloat(hullData[h.fullEdges + 3 * i]);
    float4 b = asfloat(hullData[h.fullEdges + 3 * i + 1]);
    float4 c = asfloat(hullData[h.fullEdges + 3 * i + 2]);
    return { a.xyz, float3(a.w, b.xy), float3(b.zw, c.x), c.yzw };
}

uint supportVertex(Hull h, float3 direction)
{
    uint best = 0u;
    float bestDot = -FLT_MAX;
    for (uint i = 0u; i < h.pointCount; ++i)
    {
        float d = detDot(hullPoint(h, i), direction);
        if (d > bestDot)
        {
            bestDot = d;
            best = i;
        }
    }
    return best;
}
uint supportFace(Hull h, float3 direction)
{
    uint best = 0u;
    float bestDot = -FLT_MAX;
    for (uint i = 0u; i < h.faceCount; ++i)
    {
        float d = detDot(hullPlane(h, i).xyz, direction);
        if (d > bestDot)
        {
            bestDot = d;
            best = i;
        }
    }
    return best;
}

// --- simplexes (GJK) ---

struct SimplexVertex
{
    float3 wA;
    float weight;
    float3 wB;
    uint indexA;
    float3 w;
    uint indexB;
};
struct Simplex
{
    SimplexVertex v[4];
    uint count;
};

float2 edgeWeights(float3 a, float3 b)
{
    float3 ab = b - a;
    return float2(detDot(b, ab), -detDot(a, ab));
}
float4 triangleWeights(float3 a, float3 b, float3 c)
{
    float3 n = detCross(b - a, c - a);
    return float4(detDot(detCross(b, c), n), detDot(detCross(c, a), n), detDot(detCross(a, b), n), detDot(n, n));
}

bool keep1(inout Simplex s, SimplexVertex a)
{
    s.count = 1u;
    s.v[0] = a;
    s.v[0].weight = 1.0;
    return true;
}
bool keep2(inout Simplex s, SimplexVertex a, SimplexVertex b, float2 weights)
{
    float3 ab = b.w - a.w;
    float divisor = detDot(ab, ab);
    s.count = 2u;
    s.v[0] = a;
    s.v[1] = b;
    if (divisor <= 0.0)
        return false;
    float invD = detRcp(divisor);
    s.v[0].weight = weights.x * invD;
    s.v[1].weight = weights.y * invD;
    return true;
}
bool keep3(inout Simplex s, SimplexVertex a, SimplexVertex b, SimplexVertex c, float4 weights)
{
    s.count = 3u;
    s.v[0] = a;
    s.v[1] = b;
    s.v[2] = c;
    if (weights.w <= 0.0)
        return false;
    float invW = detRcp(weights.w);
    s.v[0].weight = weights.x * invW;
    s.v[1].weight = weights.y * invW;
    s.v[2].weight = weights.z * invW;
    return true;
}

bool solve2(inout Simplex s)
{
    float2 ab = edgeWeights(s.v[0].w, s.v[1].w);
    if (ab.y <= 0)
        return keep1(s, s.v[0]);
    if (ab.x <= 0)
        return keep1(s, s.v[1]);
    return keep2(s, s.v[0], s.v[1], ab);
}

bool solve3(inout Simplex s)
{
    SimplexVertex a = s.v[0], b = s.v[1], c = s.v[2];
    float2 ab = edgeWeights(a.w, b.w), bc = edgeWeights(b.w, c.w), ca = edgeWeights(c.w, a.w);
    if (ab.y <= 0 && ca.x <= 0)
        return keep1(s, a);
    if (bc.y <= 0 && ab.x <= 0)
        return keep1(s, b);
    if (ca.y <= 0 && bc.x <= 0)
        return keep1(s, c);
    float4 abc = triangleWeights(a.w, b.w, c.w);
    if (abc.z <= 0 && ab.x > 0 && ab.y > 0)
        return keep2(s, a, b, ab);
    if (abc.x <= 0 && bc.x > 0 && bc.y > 0)
        return keep2(s, b, c, bc);
    if (abc.y <= 0 && ca.x > 0 && ca.y > 0)
        return keep2(s, c, a, ca);
    return keep3(s, a, b, c, abc);
}

float triple(float3 a, float3 b, float3 c)
{
    return detDot(a, detCross(b, c));
}

bool solve4(inout Simplex s)
{
    SimplexVertex a = s.v[0], b = s.v[1], c = s.v[2], d = s.v[3];
    float2 ab = edgeWeights(a.w, b.w), ac = edgeWeights(a.w, c.w), ad = edgeWeights(a.w, d.w);
    float2 bc = edgeWeights(b.w, c.w), cd = edgeWeights(c.w, d.w), db = edgeWeights(d.w, b.w);
    if (ab.y <= 0 && ac.y <= 0 && ad.y <= 0)
        return keep1(s, a);
    if (ab.x <= 0 && db.x <= 0 && bc.y <= 0)
        return keep1(s, b);
    if (ac.x <= 0 && bc.x <= 0 && cd.y <= 0)
        return keep1(s, c);
    if (ad.x <= 0 && cd.x <= 0 && db.y <= 0)
        return keep1(s, d);
    float4 acb = triangleWeights(a.w, c.w, b.w), abd = triangleWeights(a.w, b.w, d.w);
    float4 adc = triangleWeights(a.w, d.w, c.w), bcd = triangleWeights(b.w, c.w, d.w);
    if (abd.z <= 0 && acb.y <= 0 && ab.x > 0 && ab.y > 0)
        return keep2(s, a, b, ab);
    if (acb.z <= 0 && adc.y <= 0 && ac.x > 0 && ac.y > 0)
        return keep2(s, a, c, ac);
    if (adc.z <= 0 && abd.y <= 0 && ad.x > 0 && ad.y > 0)
        return keep2(s, a, d, ad);
    if (acb.x <= 0 && bcd.z <= 0 && bc.x > 0 && bc.y > 0)
        return keep2(s, b, c, bc);
    if (adc.x <= 0 && bcd.x <= 0 && cd.x > 0 && cd.y > 0)
        return keep2(s, c, d, cd);
    if (abd.x <= 0 && bcd.y <= 0 && db.x > 0 && db.y > 0)
        return keep2(s, d, b, db);
    float divisor = triple(b.w - a.w, c.w - a.w, d.w - a.w);
    float side = divisor < 0 ? -1 : 1;
    float4 t = side * float4(triple(b.w, c.w, d.w), triple(a.w, d.w, c.w), triple(a.w, b.w, d.w), triple(a.w, c.w, b.w));
    if (t.w < 0 && all(acb.xyz > 0))
        return keep3(s, a, c, b, acb);
    if (t.z < 0 && all(abd.xyz > 0))
        return keep3(s, a, b, d, abd);
    if (t.y < 0 && all(adc.xyz > 0))
        return keep3(s, a, d, c, adc);
    if (t.x < 0 && all(bcd.xyz > 0))
        return keep3(s, b, c, d, bcd);
    divisor *= side;
    if (divisor <= 0.0)
        return false;
    float invD = detRcp(divisor);
    s.v[0].weight = t.x * invD;
    s.v[1].weight = t.y * invD;
    s.v[2].weight = t.z * invD;
    s.v[3].weight = t.w * invD;
    return true;
}

SimplexVertex simplexVertex(float3 pA, uint indexA, float3 pB, uint indexB)
{
    return { pA, 0, pB, indexA, pB - pA, indexB };
}
