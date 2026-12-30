// Shared contact emission, warm-start lookup, and constraint preparation helper for
// broad_narrow.slang (analytical) and narrow_phase.slang (arbitrary SHAPE_HULL overflow).
// Uses 100% deterministic math (det_math.slang) and routes constraints directly to intraRaw[]
// (same 64-body tile, or static/frozen partner) or boundaryList[] (cross-tile dynamic pairs).
#pragma once
#include "physics_types.slang"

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

uint flipPair(uint p)
{
    uint owner1 = p >> 24, index1 = (p >> 16) & 255u, owner2 = (p >> 8) & 255u, index2 = p & 255u;
    return makePair(1u - owner2, index2, 1u - owner1, index1);
}

LocalManifold onePoint(float3 normal, float3 position, float separation, uint pair)
{
    LocalManifold m = (LocalManifold)0;
    m.normal = normal;
    m.count = 1u;
    m.position[0] = position;
    m.separation[0] = separation;
    m.pair[0] = pair;
    return m;
}

float massUnit(float invMass)
{
    return invMass > 0.0 ? detRcp(invMass) : 1.0;
}

float invOr0(float x)
{
    return x > 0.0 ? detRcp(x) : 0.0;
}

bool lookupWarm(uint shapeA, uint shapeB, out WarmEntry entry)
{
    entry = (WarmEntry)0;
    if (params.warmMask == 0u || params.warmStart == 0.0)
        return false;
    uint lo = min(shapeA, shapeB) + 1u;
    uint hi = max(shapeA, shapeB);
    uint at = hashPairKey(lo, hi) & params.warmMask;
    for (uint tries = 0u; tries < 256u; ++tries)
    {
        WarmEntry e = warmPrev[at];
        if (e.keyLo == 0u)
            return false;
        if (e.keyLo == lo && e.keyHi == hi)
        {
            entry = e;
            return true;
        }
        at = (at + 1u) & params.warmMask;
    }
    return false;
}

// Emits a touching contact directly as a packed Constraint + FrictionConstraint + Impulses
// + ContactMeta, and routes it to intraRaw[] or boundaryList[] (plus bouncyList[] if bouncy).
void emitContact(uint shapeA, uint shapeB, ShapeMat matA, ShapeMat matB, Body bA, Body bB, LocalManifold m)
{
    if (m.count == 0u)
        return;

    uint bodyA = shapes[shapeA].body;
    uint bodyB = shapes[shapeB].body;
    uint sortedA = tileMap[bodyToSortedAt(bodyA)];
    uint sortedB = tileMap[bodyToSortedAt(bodyB)];
    bool dynA = (bA.flags & BODY_DYNAMIC) != 0u && sortedA != NO_TILE;
    bool dynB = (bB.flags & BODY_DYNAMIC) != 0u && sortedB != NO_TILE;
    if (!dynA && !dynB)
    {
        if ((bA.flags & BODY_FROZEN) != 0u && (tileMap[bodyStillAt(bodyB)] & IS_MOVING) != 0u)
            InterlockedOr(tileMap[bodyStillAt(bodyA)], NEAR_MOVING);
        if ((bB.flags & BODY_FROZEN) != 0u && (tileMap[bodyStillAt(bodyA)] & IS_MOVING) != 0u)
            InterlockedOr(tileMap[bodyStillAt(bodyB)], NEAR_MOVING);
        return;
    }

    uint rawIdx;
    InterlockedAdd(counters[CTR_CONSTRAINTS], 1u, rawIdx);
    uint mi = rawIdx;
    if (mi >= params.constraintCapacity)
    {
        InterlockedAdd(counters[CTR_DROPPED], 1u);
        return;
    }

    // Material mixing (matches Box3D defaults)
    float friction = detSqrt(matA.friction * matB.friction);
    float restitution = max(matA.restitution, matB.restitution);
    float rollingResistance = max(matA.rollingResistance, matB.rollingResistance) * max(matA.rollingRadius, matB.rollingRadius);
    float3 tangentVel = float3(0.0, 0.0, 0.0);
    if (any(matA.tangentVelocity != 0.0) || any(matB.tangentVelocity != 0.0))
        tangentVel = rotate(bA.q, matA.tangentVelocity) - rotate(bB.q, matB.tangentVelocity);

    // Transform manifold normal & anchor points from shape A local space to world COM-relative anchors
    float3 worldNormal = detSafeNormalize(rotate(bA.q, m.normal));
    uint packedNormal = detPackNormal(worldNormal);
    float3 normal = detUnpackNormal(packedNormal);
    float3 t1 = perp(normal);
    float3 t2 = detCross(t1, normal);

    float3 fromA = bA.p - bA.center;
    float3 fromB = bA.p - bB.center;
    float3 offset = fromB - fromA;

    State stateA = states[bodyA];
    State stateB = states[bodyB];
    float invMassA = dynA ? stateA.invMass : 0.0;
    float invMassB = dynB ? stateB.invMass : 0.0;
    float invMass = invMassA + invMassB;
    Sym3 iA = dynA ? inertiaOf(stateA) : (Sym3)0;
    Sym3 iB = dynB ? inertiaOf(stateB) : (Sym3)0;

    bool isStatic = !dynA || !dynB;
    bool hitEvents = ((shapes[shapeA].flags | shapes[shapeB].flags) & SHAPE_HIT_EVENTS) != 0u;
    bool onB = invMassB >= invMassA;

    uint tileA = dynA ? (sortedA / TILE_SIZE) : NO_TILE;
    uint tileB = dynB ? (sortedB / TILE_SIZE) : NO_TILE;
    bool isBoundary = dynA && dynB && (tileA != tileB);

    Constraint r = (Constraint)0;
    r.bodyA = dynA ? sortedA : (params.bodyStride + bodyA);
    r.bodyB = dynB ? sortedB : (params.bodyStride + bodyB);
    r.normal = packedNormal;
    r.info = m.count | (isStatic ? CONSTRAINT_STATIC : 0u) | (dynA ? CONSTRAINT_DYNAMIC_A : 0u) |
             (dynB ? CONSTRAINT_DYNAMIC_B : 0u) | (restitution > 0.0 ? CONSTRAINT_BOUNCY : 0u) |
             (onB ? CONSTRAINT_ANCHOR_B : 0u) | (hitEvents ? CONSTRAINT_HIT_EVENTS : 0u) |
             (isBoundary ? CONSTRAINT_BOUNDARY : 0u);
    r.offset = detPackHalves(float4(clamp(offset, -65504.0, 65504.0), 0.0));

    float3 offsetA = onB ? -offset : float3(0.0, 0.0, 0.0);
    float3 offsetB = onB ? float3(0.0, 0.0, 0.0) : offset;

    float slop = params.linearSlop;
    float separationFloor = ((bA.flags | bB.flags) & BODY_HAD_TOI) != 0u ? 0.01 * slop : -DET_FLT_MAX;
    float deepest = ((bA.flags | bB.flags) & BODY_FROZEN) != 0u ? -slop : -DET_FLT_MAX;

    float unit = massUnit(invMass);
    float totalWeight = 0.0;
    float3 center = float3(0.0, 0.0, 0.0);
    float3 anchors[4] = { float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 0.0) };
    float4 separations = float4(0.0, 0.0, 0.0, 0.0);

    for (uint i = 0u; i < m.count; ++i)
    {
        float3 rA = rotate(bA.q, m.position[i]) + fromA;
        float3 rB = rA + offset;
        float sep = m.separation[i];
        float weight = clamp(2.0 - detDiv(sep, speculativeDistance()), 1.0e-10, 1.0);
        anchors[i] = onB ? rB : rA;
        center += weight * anchors[i];
        totalWeight += weight;
        separations[i] = max(deepest, sep > -2.0 * slop ? max(sep, separationFloor) : sep);
    }
    r.setAnchors(0u, detPackPair(anchors[0], anchors[1]));
    r.setAnchors(1u, detPackPair(anchors[2], anchors[3]));
    r.separation = detPackHalves(separations);

    float4 normalMass = float4(0.0, 0.0, 0.0, 0.0);
    float4 relVel = float4(0.0, 0.0, 0.0, 0.0);
    bool bouncyHit = false;
    bool staticA = (bA.flags & (BODY_STATIC | BODY_FROZEN)) != 0u;
    bool staticB = (bB.flags & (BODY_STATIC | BODY_FROZEN)) != 0u;
    float3 vA = staticA ? float3(0.0, 0.0, 0.0) : stateA.v;
    float3 wA = staticA ? float3(0.0, 0.0, 0.0) : stateA.w;
    float3 vB = staticB ? float3(0.0, 0.0, 0.0) : stateB.v;
    float3 wB = staticB ? float3(0.0, 0.0, 0.0) : stateB.w;

    for (uint n = 0u; n < m.count; ++n)
    {
        float3 evenA, oddA;
        detUnpackPair(r.anchors(n >> 1u), evenA, oddA);
        float3 anc = (n & 1u) != 0u ? oddA : evenA;
        float3 rA = anc + offsetA;
        float3 rB = anc + offsetB;
        float3 rnA = detCross(rA, normal);
        float3 rnB = detCross(rB, normal);
        float k = invMass + detDot(rnA, mulSym(iA, rnA)) + detDot(rnB, mulSym(iB, rnB));
        normalMass[n] = detDiv(invOr0(k), unit);
        relVel[n] = detDot(normal, (vB + detCross(wB, rB)) - (vA + detCross(wA, rA)));
        if (restitution > 0.0 && relVel[n] < -params.restitutionThreshold)
            bouncyHit = true;
    }
    r.normalMass = detPackHalves(min(normalMass, float4(65504.0, 65504.0, 65504.0, 65504.0)));

    FrictionConstraint f = (FrictionConstraint)0;
    f.materials = detPackHalves(float4(restitution, rollingResistance, 0.0, 0.0)).x;
    f.tangentVelocity = detPackHalves(float4(detDot(tangentVel, t1), detDot(tangentVel, t2), 0.0, 0.0)).x;
    f.relativeVelocity = detPackHalves(relVel);
    f.center = detPackHalves(float4(clamp(invOr0(totalWeight) * center, -65504.0, 65504.0), friction));

    float3 cUnpacked = detUnpackHalves(f.center).xyz;
    float3 centerA = cUnpacked + offsetA;
    float3 centerB = cUnpacked + offsetB;
    float3 rtA1 = detCross(centerA, t1), rtA2 = detCross(centerA, t2);
    float3 rtB1 = detCross(centerB, t1), rtB2 = detCross(centerB, t2);
    float3 iA2 = mulSym(iA, rtA2), iB2 = mulSym(iB, rtB2);
    float kxx = invMass + detDot(rtA1, mulSym(iA, rtA1)) + detDot(rtB1, mulSym(iB, rtB1));
    float kyy = invMass + detDot(rtA2, iA2) + detDot(rtB2, iB2);
    float kxy = detDot(rtA1, iA2) + detDot(rtB1, iB2);
    float det = kxx * kyy - kxy * kxy;
    float invDet = abs(det) > TINY && totalWeight > 0.0 ? detRcp(det) : 0.0;
    float twistK = detDot(normal, mulSym(addSym(iA, iB), normal));
    float4 frictionMass = float4(invDet * kyy, -invDet * kxy, invDet * kxx, invOr0(twistK));
    f.mass = detPackHalves(clamp(detDiv(frictionMass.x, unit) * float4(1.0, 0.0, 0.0, 0.0) +
                                     detDiv(frictionMass.y, unit) * float4(0.0, 1.0, 0.0, 0.0) +
                                     detDiv(frictionMass.z, unit) * float4(0.0, 0.0, 1.0, 0.0) +
                                     detDiv(frictionMass.w, unit) * float4(0.0, 0.0, 0.0, 1.0),
                                 -65504.0, 65504.0));

    // Feature-matched 64B warm-start cache lookup (skip thawed bodies, verify normal alignment, reproject world friction)
    Impulses s = (Impulses)0;
    WarmEntry warm;
    if (((tileMap[bodyStillAt(bodyA)] | tileMap[bodyStillAt(bodyB)]) & THAWED) == 0u && lookupWarm(shapeA, shapeB, warm))
    {
        float3 oldNormal = detUnpackNormal(warm.packedNormal);
        if (detDot(oldNormal, normal) > 0.90)
        {
            float ws = params.warmStart;
            uint prevCount = (warm.twistMeta >> 16u) & 7u;
            float3 worldFric = detUnpackHalves(warm.worldFric.xy).xyz;
            s.friction = ws * float2(detDot(worldFric, t1), detDot(worldFric, t2));
            s.twist = ws * detF16ToF32(warm.twistMeta & 0xFFFFu);
            if (prevCount == 1u)
            {
                for (uint p = 0u; p < m.count; ++p)
                {
                    if (m.pair[p] == warm.pairIds.x)
                    {
                        s.normal[p] = ws * warm.normalImp.x;
                        break;
                    }
                }
                if (m.count == 1u && rollingResistance > 0.0 && m.pair[0] == warm.pairIds.x)
                    s.rolling = ws * warm.normalImp.yzw;
            }
            else if (prevCount > 1u)
            {
                for (uint p = 0u; p < m.count; ++p)
                {
                    for (uint q = 0u; q < prevCount; ++q)
                    {
                        if (m.pair[p] == warm.pairIds[q])
                        {
                            s.normal[p] = ws * warm.normalImp[q];
                            break;
                        }
                    }
                }
            }
            InterlockedAdd(counters[CTR_WARM_USED], 1u);
        }
    }

    storeConstraint(mi, r);
    storeFriction(mi, f);
    storeImpulses(mi, s);
    ContactMeta meta = { shapeA, shapeB, bodyA, bodyB, uint4(m.pair[0], m.pair[1], m.pair[2], m.pair[3]) };
    storeContactMeta(mi, meta);

    if (bouncyHit)
    {
        uint bSlot;
        InterlockedAdd(counters[CTR_BOUNCY], 1u, bSlot);
        if (bSlot < params.constraintCapacity)
            lists[params.offBouncyList + bSlot] = mi;
        counters[CTR_RESTITUTION] = 1u;
    }

    if (isBoundary)
    {
        uint slot;
        InterlockedAdd(counters[CTR_BOUNDARY], 1u, slot);
        if (slot < params.constraintCapacity)
            lists[params.offBoundaryList + slot] = mi;
        InterlockedAdd(tileMap[boundaryDegAt(sortedA)], 1u);
        InterlockedAdd(tileMap[boundaryDegAt(sortedB)], 1u);
    }
    else
    {
        uint tile = dynA ? tileA : tileB;
        uint slot;
        InterlockedAdd(counters[CTR_INTRA_RAW], 1u, slot);
        if (slot < params.constraintCapacity)
        {
            lists[params.offIntraRaw + 2u * slot] = mi;
            lists[params.offIntraRaw + 2u * slot + 1u] = tile;
        }
        InterlockedAdd(tileMap[tileCountAt(tile)], 1u);
    }
}
