// Deterministic Mass-Split Fixed-Point Boundary Solver (replaces contact_solver.slang).
// Solves cross-tile dynamic contacts + spilled dense-tile contacts + CPU-injected contacts
// using modular 32-bit fixed-point InterlockedAdd into boundaryDelta[] (100% order-independent!).
// Also handles indirect restitution over bouncyList[] and warm-start storage into warmCurr[].
#include "contact_constraints.slang"

[[vk::binding(18, 0)]] StructuredBuffer<CpuContact> cpuContacts : register(t2);
[[vk::binding(19, 0)]] StructuredBuffer<Manifold> cpuManifolds : register(t3);
[[vk::binding(13, 0)]] RWStructuredBuffer<uint> auxU13 : register(u13);
[[vk::binding(15, 0)]] RWStructuredBuffer<Hit> hitsOut : register(u15);
[[vk::binding(14, 0)]] RWStructuredBuffer<CpuImpulse> cpuImpulsesOut : register(u14);
[[vk::binding(29, 0)]] RWStructuredBuffer<uint> warmSlotsOut : register(u24);

float boundaryScale(Constraint c)
{
    uint dA = (c.info & CONSTRAINT_DYNAMIC_A) != 0u ? max(tileMap[boundaryDegAt(c.bodyA)], 1u) : 1u;
    uint dB = (c.info & CONSTRAINT_DYNAMIC_B) != 0u ? max(tileMap[boundaryDegAt(c.bodyB)], 1u) : 1u;
    return detRcp(float(max(dA, dB)));
}

uint boundaryPriority(uint lo, uint hi, uint round)
{
    uint x = ((lo ^ hi) ^ (round * 0x9E3779u)) & 0xFFFFFFu;
    x = (x * 0x45D9F3Bu) & 0xFFFFFFu;
    x ^= x >> 12u;
    x = (x * 0x119DE1Fu) & 0xFFFFFFu;
    return ((round + 1u) << 24u) | x;
}

uint nthBit(uint mask, uint n)
{
    for (uint k = 0u; k < n; ++k)
        mask &= mask - 1u;
    return firstbitlow(mask);
}

// Convert CPU-injected contacts (meshes, heightfields, compounds) into boundary constraints.
[shader("compute")]
[numthreads(64, 1, 1)]
void prepareCpuContacts(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    CpuContact contact = cpuContacts[i];
    if (contact.bodyA >= params.bodyStride || contact.bodyB >= params.bodyStride)
        return;
    uint sA = tileMap[bodyToSortedAt(contact.bodyA)];
    uint sB = tileMap[bodyToSortedAt(contact.bodyB)];
    Body a = bodies[contact.bodyA];
    Body b = bodies[contact.bodyB];
    bool dynA = (a.flags & BODY_DYNAMIC) != 0u && sA != NO_TILE;
    bool dynB = (b.flags & BODY_DYNAMIC) != 0u && sB != NO_TILE;
    if (!dynA && !dynB)
        return;
    State stA = dynA ? solverStates[sA] : solverStates[params.bodyStride + contact.bodyA];
    State stB = dynB ? solverStates[sB] : solverStates[params.bodyStride + contact.bodyB];
    float invMass = stA.invMass + stB.invMass;
    Sym3 iA = inertiaOf(stA), iB = inertiaOf(stB);

    uint gpuBase = counters[CTR_CONSTRAINTS];
    for (uint k = 0u; k < contact.manifoldCount; ++k)
    {
        uint cpuIdx = contact.manifoldStart + k;
        uint mi = gpuBase + cpuIdx;
        if (mi >= params.constraintCapacity)
            continue;
        Manifold m = cpuManifolds[cpuIdx];
        uint pCount = min(m.pointCount, 4u);
        uint packedNormal = detPackNormal(m.normal);
        float3 normal = detUnpackNormal(packedNormal);
        float3 t1 = perp(normal);
        float3 t2 = detCross(t1, normal);
        bool onB = stB.invMass >= stA.invMass;

        Constraint r = (Constraint)0;
        r.bodyA = dynA ? sA : (params.bodyStride + contact.bodyA);
        r.bodyB = dynB ? sB : (params.bodyStride + contact.bodyB);
        r.normal = packedNormal;
        r.info = pCount | (((a.flags | b.flags) & BODY_STATIC) != 0u ? CONSTRAINT_STATIC : 0u) |
                 (dynA ? CONSTRAINT_DYNAMIC_A : 0u) | (dynB ? CONSTRAINT_DYNAMIC_B : 0u) |
                 (contact.restitution > 0.0 ? CONSTRAINT_BOUNCY : 0u) | (onB ? CONSTRAINT_ANCHOR_B : 0u) |
                 CONSTRAINT_BOUNDARY;
        r.offset = detPackHalves(float4(clamp(m.offset, -65504.0, 65504.0), 0.0));

        float3 offsetA = onB ? -m.offset : float3(0.0, 0.0, 0.0);
        float3 offsetB = onB ? float3(0.0, 0.0, 0.0) : m.offset;
        float unit = massUnit(invMass);
        float totalW = 0.0;
        float3 center = float3(0.0, 0.0, 0.0);
        float3 anchors[4] = { float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 0.0), float3(0.0, 0.0, 0.0) };
        float4 seps = float4(0.0, 0.0, 0.0, 0.0);
        Impulses s = (Impulses)0;
        float ws = params.warmStart;
        s.twist = ws * m.twistImpulse;
        s.friction = ws * float2(detDot(m.frictionImpulse, t1), detDot(m.frictionImpulse, t2));
        if (contact.rollingResistance > 0.0)
            s.rolling = ws * m.rollingImpulse;

        for (uint p = 0u; p < pCount; ++p)
        {
            ManifoldPoint mp = m.points[p];
            float3 rA = mp.anchorA;
            float3 rB = rA + m.offset;
            float w = clamp(2.0 - detDiv(mp.separation, speculativeDistance()), 1.0e-10, 1.0);
            anchors[p] = onB ? rB : rA;
            center += w * anchors[p];
            totalW += w;
            seps[p] = mp.separation;
            s.normal[p] = ws * m.normalImpulse[p];
        }
        r.setAnchors(0u, detPackPair(anchors[0], anchors[1]));
        r.setAnchors(1u, detPackPair(anchors[2], anchors[3]));
        r.separation = detPackHalves(seps);

        Contacts u = unpackContacts(r, invMass);
        float4 normalMass = float4(0.0, 0.0, 0.0, 0.0);
        float4 relVel = float4(0.0, 0.0, 0.0, 0.0);
        bool bouncyHit = false;
        for (uint n = 0u; n < pCount; ++n)
        {
            float3 rA, rB;
            anchorsOf(r, u, n, rA, rB);
            float3 rnA = detCross(rA, normal), rnB = detCross(rB, normal);
            float K = invMass + detDot(rnA, mulSym(iA, rnA)) + detDot(rnB, mulSym(iB, rnB));
            normalMass[n] = detDiv(invOr0(K), unit);
            relVel[n] = detDot(normal, (stB.v + detCross(stB.w, rB)) - (stA.v + detCross(stA.w, rA)));
            if (contact.restitution > 0.0 && relVel[n] < -params.restitutionThreshold)
                bouncyHit = true;
        }
        r.normalMass = detPackHalves(min(normalMass, float4(65504.0, 65504.0, 65504.0, 65504.0)));

        FrictionConstraint f = (FrictionConstraint)0;
        f.materials = detPackHalves(float4(contact.restitution, contact.rollingResistance, 0.0, 0.0)).x;
        f.tangentVelocity = detPackHalves(float4(detDot(contact.tangentVelocity, t1), detDot(contact.tangentVelocity, t2), 0.0, 0.0)).x;
        f.relativeVelocity = detPackHalves(relVel);
        f.center = detPackHalves(float4(clamp(invOr0(totalW) * center, -65504.0, 65504.0), contact.friction));
        float3 cU = detUnpackHalves(f.center).xyz;
        float3 cA = cU + offsetA, cB = cU + offsetB;
        float3 rtA1 = detCross(cA, t1), rtA2 = detCross(cA, t2);
        float3 rtB1 = detCross(cB, t1), rtB2 = detCross(cB, t2);
        float3 iA2 = mulSym(iA, rtA2), iB2 = mulSym(iB, rtB2);
        float kxx = invMass + detDot(rtA1, mulSym(iA, rtA1)) + detDot(rtB1, mulSym(iB, rtB1));
        float kyy = invMass + detDot(rtA2, iA2) + detDot(rtB2, iB2);
        float kxy = detDot(rtA1, iA2) + detDot(rtB1, iB2);
        float det = kxx * kyy - kxy * kxy;
        float invDet = abs(det) > TINY && totalW > 0.0 ? detRcp(det) : 0.0;
        float twistK = detDot(normal, mulSym(addSym(iA, iB), normal));
        f.mass = detPackHalves(clamp(float4(detDiv(invDet * kyy, unit), detDiv(-invDet * kxy, unit),
                                            detDiv(invDet * kxx, unit), detDiv(invOr0(twistK), unit)),
                                     -65504.0, 65504.0));

        storeConstraint(mi, r);
        storeFriction(mi, f);
        storeImpulses(mi, s);
        ContactMeta meta = (ContactMeta)0;
        meta.shapeA = contact.bodyA;
        meta.shapeB = contact.bodyB ^ (k * 0x45D9F3u);
        meta.bodyA = contact.bodyA;
        meta.bodyB = contact.bodyB;
        storeContactMeta(mi, meta);

        uint bSlot;
        InterlockedAdd(counters[CTR_BOUNDARY], 1u, bSlot);
        if (bSlot < params.constraintCapacity)
            lists[params.offBoundaryList + bSlot] = mi;
        if (dynA) InterlockedAdd(tileMap[boundaryDegAt(sA)], 1u);
        if (dynB) InterlockedAdd(tileMap[boundaryDegAt(sB)], 1u);
        if (bouncyHit)
        {
            uint bnSlot;
            InterlockedAdd(counters[CTR_BOUNCY], 1u, bnSlot);
            if (bnSlot < params.constraintCapacity)
                lists[params.offBouncyList + bnSlot] = mi;
            counters[CTR_RESTITUTION] = 1u;
        }
    }
}

// --- Deterministic 12-color conflict-free boundary graph coloring ---
// Uses grid[bndColorBase .. bndColorBase + (1 + BND_COLOR_COUNT) * active) for per-body color masks and claims.
// Uses lists[offBoxQueue ..) for assigned/proposed colors and lists[offIntraRaw ..) for color-sorted boundary indices.

[shader("compute")]
[numthreads(64, 1, 1)]
void clearBoundaryClaims(uint i : SV_DispatchThreadID)
{
    uint total = (1u + BND_COLOR_COUNT) * counters[CTR_ACTIVE];
    if (i < total)
        grid[push.b + i] = 0u;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void initBoundaryColors(uint i : SV_DispatchThreadID)
{
    uint bndCount = min(counters[CTR_BOUNDARY], params.constraintCapacity);
    if (i < bndCount)
        lists[params.offBoxQueue + i] = BND_COLOR_COUNT;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void proposeBoundaryColors(uint i : SV_DispatchThreadID)
{
    uint bndCount = min(counters[CTR_BOUNDARY], params.constraintCapacity);
    if (i >= bndCount)
        return;
    uint propAt = params.offBoxQueue + params.constraintCapacity + i;
    lists[propAt] = BND_COLOR_COUNT;
    if (lists[params.offBoxQueue + i] < BND_COLOR_COUNT)
        return;
    uint mi = lists[params.offBoundaryList + i];
    Constraint c = loadConstraint(mi);
    bool dynA = (c.info & CONSTRAINT_DYNAMIC_A) != 0u;
    bool dynB = (c.info & CONSTRAINT_DYNAMIC_B) != 0u;
    uint maskBase = push.b;
    uint claimsBase = push.b + counters[CTR_ACTIVE];
    uint used = (dynA ? grid[maskBase + c.bodyA] : 0u) | (dynB ? grid[maskBase + c.bodyB] : 0u);
    uint freeMask = (~used) & ((1u << BND_COLOR_COUNT) - 1u);
    if (freeMask == 0u)
        return;
    ContactMeta meta = loadContactMeta(mi);
    uint prio = boundaryPriority(min(meta.shapeA, meta.shapeB), max(meta.shapeA, meta.shapeB), push.start);
    uint spread = min(countbits(freeMask), 2u * push.start + 1u);
    uint col = nthBit(freeMask, (prio >> 7u) % spread);
    lists[propAt] = col;
    if (dynA)
        InterlockedMax(grid[claimsBase + c.bodyA * BND_COLOR_COUNT + col], prio);
    if (dynB)
        InterlockedMax(grid[claimsBase + c.bodyB * BND_COLOR_COUNT + col], prio);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void claimBoundaryColors(uint i : SV_DispatchThreadID)
{
    uint bndCount = min(counters[CTR_BOUNDARY], params.constraintCapacity);
    if (i >= bndCount)
        return;
    uint col = lists[params.offBoxQueue + params.constraintCapacity + i];
    if (col >= BND_COLOR_COUNT)
        return;
    uint mi = lists[params.offBoundaryList + i];
    Constraint c = loadConstraint(mi);
    bool dynA = (c.info & CONSTRAINT_DYNAMIC_A) != 0u;
    bool dynB = (c.info & CONSTRAINT_DYNAMIC_B) != 0u;
    uint maskBase = push.b;
    uint claimsBase = push.b + counters[CTR_ACTIVE];
    ContactMeta meta = loadContactMeta(mi);
    uint prio = boundaryPriority(min(meta.shapeA, meta.shapeB), max(meta.shapeA, meta.shapeB), push.start);
    if ((dynA && grid[claimsBase + c.bodyA * BND_COLOR_COUNT + col] != prio) ||
        (dynB && grid[claimsBase + c.bodyB * BND_COLOR_COUNT + col] != prio))
        return;
    uint bit = 1u << col;
    if (dynA)
        InterlockedOr(grid[maskBase + c.bodyA], bit);
    if (dynB)
        InterlockedOr(grid[maskBase + c.bodyB], bit);
    lists[params.offBoxQueue + i] = col;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void finishBoundaryColors(uint i : SV_DispatchThreadID)
{
    uint bndCount = min(counters[CTR_BOUNDARY], params.constraintCapacity);
    if (i >= bndCount)
        return;
    uint col = lists[params.offBoxQueue + i];
    InterlockedAdd(counters[CTR_BND_COLOR_SIZE + col], 1u);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void writeBoundaryColorArgs()
{
    uint run = 0u;
    for (uint col = 0u; col <= BND_COLOR_COUNT; ++col)
    {
        uint sz = counters[CTR_BND_COLOR_SIZE + col];
        counters[CTR_BND_COLOR_START + col] = run;
        counters[CTR_BND_COLOR_CURSOR + col] = 0u;
        run += sz;
        writeDispatchArgs(auxU13, ARGS_BND_COLOR + col, (sz + 63u) / 64u);
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void scatterBoundaryColors(uint i : SV_DispatchThreadID)
{
    uint bndCount = min(counters[CTR_BOUNDARY], params.constraintCapacity);
    if (i >= bndCount)
        return;
    uint col = lists[params.offBoxQueue + i];
    uint mi = lists[params.offBoundaryList + i];
    uint slot;
    InterlockedAdd(counters[CTR_BND_COLOR_CURSOR + col], 1u, slot);
    lists[params.offIntraRaw + counters[CTR_BND_COLOR_START + col] + slot] = mi;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void applyBoundaryWarmStart(uint i : SV_DispatchThreadID)
{
    if (i >= min(counters[CTR_BOUNDARY], params.constraintCapacity))
        return;
    uint mi = lists[params.offIntraRaw + i];
    Constraint c = loadConstraint(mi);
    State a = solverStates[c.bodyA];
    State b = solverStates[c.bodyB];
    Impulses held = loadImpulses(mi);
    if (i >= counters[CTR_BND_COLOR_START + BND_COLOR_COUNT])
    {
        float scale = boundaryScale(c);
        held.normal *= scale;
        held.friction *= scale;
        held.twist *= scale;
        held.rolling *= scale;
        storeImpulses(mi, held);
    }
    float3 dvA, dwA, dvB, dwB;
    computeWarmDelta(c, loadFriction(mi), held, a, b, dvA, dwA, dvB, dwB);
    if ((c.info & CONSTRAINT_DYNAMIC_A) != 0u)
        addBoundaryDelta(c.bodyA, dvA, dwA);
    if ((c.info & CONSTRAINT_DYNAMIC_B) != 0u)
        addBoundaryDelta(c.bodyB, dvB, dwB);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void boundaryPushColor(uint i : SV_DispatchThreadID)
{
    if (i >= counters[CTR_BND_COLOR_SIZE + push.a])
        return;
    uint mi = lists[params.offIntraRaw + counters[CTR_BND_COLOR_START + push.a] + i];
    Constraint c = loadConstraint(mi);
    State a = solverStates[c.bodyA];
    State b = solverStates[c.bodyB];
    Impulses held = loadImpulses(mi);
    float3 dvA, dwA, dvB, dwB;
    pushBodies(c, held, a, b, turnOf(a), turnOf(b), 1.0, dvA, dwA, dvB, dwB);
    storeImpulses(mi, held);
    if ((c.info & CONSTRAINT_DYNAMIC_A) != 0u)
    {
        solverStates[c.bodyA].v = a.v;
        solverStates[c.bodyA].w = a.w;
    }
    if ((c.info & CONSTRAINT_DYNAMIC_B) != 0u)
    {
        solverStates[c.bodyB].v = b.v;
        solverStates[c.bodyB].w = b.w;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void boundaryRelaxColor(uint i : SV_DispatchThreadID)
{
    if (i >= counters[CTR_BND_COLOR_SIZE + push.a])
        return;
    uint mi = lists[params.offIntraRaw + counters[CTR_BND_COLOR_START + push.a] + i];
    Constraint c = loadConstraint(mi);
    State a = solverStates[c.bodyA];
    State b = solverStates[c.bodyB];
    Impulses held = loadImpulses(mi);
    float3 dvA, dwA, dvB, dwB;
    relaxBodies(c, loadFriction(mi), held, a, b, turnOf(a), turnOf(b), 1.0, dvA, dwA, dvB, dwB);
    storeImpulses(mi, held);
    if ((c.info & CONSTRAINT_DYNAMIC_A) != 0u)
    {
        solverStates[c.bodyA].v = a.v;
        solverStates[c.bodyA].w = a.w;
    }
    if ((c.info & CONSTRAINT_DYNAMIC_B) != 0u)
    {
        solverStates[c.bodyB].v = b.v;
        solverStates[c.bodyB].w = b.w;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void boundaryPushOverflow(uint i : SV_DispatchThreadID)
{
    if (i >= counters[CTR_BND_COLOR_SIZE + BND_COLOR_COUNT])
        return;
    uint mi = lists[params.offIntraRaw + counters[CTR_BND_COLOR_START + BND_COLOR_COUNT] + i];
    Constraint c = loadConstraint(mi);
    State a = solverStates[c.bodyA];
    State b = solverStates[c.bodyB];
    Impulses held = loadImpulses(mi);
    float scale = boundaryScale(c);
    float3 dvA, dwA, dvB, dwB;
    pushBodies(c, held, a, b, turnOf(a), turnOf(b), scale, dvA, dwA, dvB, dwB);
    storeImpulses(mi, held);
    if ((c.info & CONSTRAINT_DYNAMIC_A) != 0u)
        addBoundaryDelta(c.bodyA, dvA, dwA);
    if ((c.info & CONSTRAINT_DYNAMIC_B) != 0u)
        addBoundaryDelta(c.bodyB, dvB, dwB);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void boundaryRelaxOverflow(uint i : SV_DispatchThreadID)
{
    if (i >= counters[CTR_BND_COLOR_SIZE + BND_COLOR_COUNT])
        return;
    uint mi = lists[params.offIntraRaw + counters[CTR_BND_COLOR_START + BND_COLOR_COUNT] + i];
    Constraint c = loadConstraint(mi);
    State a = solverStates[c.bodyA];
    State b = solverStates[c.bodyB];
    Impulses held = loadImpulses(mi);
    float scale = boundaryScale(c);
    float3 dvA, dwA, dvB, dwB;
    relaxBodies(c, loadFriction(mi), held, a, b, turnOf(a), turnOf(b), scale, dvA, dwA, dvB, dwB);
    storeImpulses(mi, held);
    if ((c.info & CONSTRAINT_DYNAMIC_A) != 0u)
        addBoundaryDelta(c.bodyA, dvA, dwA);
    if ((c.info & CONSTRAINT_DYNAMIC_B) != 0u)
        addBoundaryDelta(c.bodyB, dvB, dwB);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void applyBoundaryDelta(uint s : SV_DispatchThreadID)
{
    if (s >= counters[CTR_ACTIVE])
        return;
    BoundaryDelta bd = boundaryDelta[s];
    if ((bd.dvx | bd.dvy | bd.dvz | bd.dwx | bd.dwy | bd.dwz) != 0)
    {
        solverStates[s].v += fromFixed32(int3(bd.dvx, bd.dvy, bd.dvz));
        solverStates[s].w += fromFixed32(int3(bd.dwx, bd.dwy, bd.dwz));
        BoundaryDelta zero = (BoundaryDelta)0;
        boundaryDelta[s] = zero;
    }
    if (push.a == 1u)
    {
        uint bodyId = tileMap[sortedToBodyAt(s)];
        if (bodyId != NO_TILE)
        {
            uint flags = masses[bodyId].flags;
            if ((flags & BODY_DYNAMIC) == 0u && (flags & BODY_FROZEN) == 0u)
            {
                State st = solverStates[s];
                float3 capDV, capDW;
                moveBodyState(flags, st, capDV, capDW);
                solverStates[s] = st;
                State ks = st;
                ks.invMass = 0.0;
                ks.i0 = 0u;
                ks.i1 = 0u;
                ks.i2 = 0u;
                solverStates[params.bodyStride + bodyId] = ks;
                masses[bodyId].flags = flags;
            }
        }
    }
}

// Indirect dispatch over bouncyList[] only (0 groups = 0 ms when nothing bounces!).
[shader("compute")]
[numthreads(64, 1, 1)]
void restituteBouncy(uint i : SV_DispatchThreadID)
{
    if (i >= min(counters[CTR_BOUNCY], params.constraintCapacity) || counters[CTR_RESTITUTION] == 0u)
        return;
    uint mi = lists[params.offBouncyList + i];
    Constraint c = loadConstraint(mi);
    State a = solverStates[c.bodyA];
    State b = solverStates[c.bodyB];
    Impulses held = loadImpulses(mi);
    float scale = (c.info & CONSTRAINT_BOUNDARY) != 0u ? boundaryScale(c) : 1.0;
    float3 dvA, dwA, dvB, dwB;
    restituteBodies(c, loadFriction(mi), held, a, b, scale, dvA, dwA, dvB, dwB);
    storeImpulses(mi, held);
    if ((c.info & CONSTRAINT_DYNAMIC_A) != 0u)
        addBoundaryDelta(c.bodyA, dvA, dwA);
    if ((c.info & CONSTRAINT_DYNAMIC_B) != 0u)
        addBoundaryDelta(c.bodyB, dvB, dwB);
}

// Store surviving touching impulses into compact 32B warmCurr[] hash table,
// emit hit events, and spread unrest to touching frozen bodies via InterlockedOr.
[shader("compute")]
[numthreads(64, 1, 1)]
void storeWarmAndEvents(uint rawIdx : SV_DispatchThreadID)
{
    if (rawIdx >= counters[CTR_CONSTRAINTS])
        return;
    uint mi = rawIdx;
    if (mi >= params.constraintCapacity)
        return;
    Constraint c = loadConstraint(mi);
    Impulses s = loadImpulses(mi);
    ContactMeta meta = loadContactMeta(mi);
    if (meta.bodyA >= params.bodyStride || meta.bodyB >= params.bodyStride)
        return;
    uint count = c.info & CONSTRAINT_POINTS;

    float totalImp = 0.0;
    for (uint k = 0u; k < count; ++k)
        totalImp += s.normal[k] + s.totalNormal[k];

    // Insert touching contacts into 64B ping-pong warmCurr hash table with normal, feature IDs, and world friction.
    if (params.warmMask > 0u && totalImp > 0.0)
    {
        uint lo = min(meta.shapeA, meta.shapeB) + 1u;
        uint hi = max(meta.shapeA, meta.shapeB);
        uint at = hashPairKey(lo, hi) & params.warmMask;
        for (uint tries = 0u; tries < 256u; ++tries)
        {
            uint was;
#ifdef FALCON_WGSL
            EXCHANGE_IF(warmCurrWords, at * 16u, 0u, lo, was);
            if (was == 0u)
            {
                float3 normal = detUnpackNormal(c.normal);
                float3 t1 = perp(normal);
                float3 worldFric = s.friction.x * t1 + s.friction.y * detCross(t1, normal);
                uint base = at * 16u;
                warmCurrWords[base + 1u] = hi;
                warmCurrWords[base + 2u] = c.normal;
                warmCurrWords[base + 3u] = (detF32ToF16(s.twist) & 0xFFFFu) | (count << 16u);
                float4 nImp = (count == 1u) ? float4(s.normal.x, s.rolling) : s.normal;
                warmCurrWords[base + 4u] = asuint(nImp.x);
                warmCurrWords[base + 5u] = asuint(nImp.y);
                warmCurrWords[base + 6u] = asuint(nImp.z);
                warmCurrWords[base + 7u] = asuint(nImp.w);
                warmCurrWords[base + 8u] = meta.pairIds.x;
                warmCurrWords[base + 9u] = meta.pairIds.y;
                warmCurrWords[base + 10u] = meta.pairIds.z;
                warmCurrWords[base + 11u] = meta.pairIds.w;
                uint2 wf = detPackHalves(float4(worldFric, 0.0));
                warmCurrWords[base + 12u] = wf.x;
                warmCurrWords[base + 13u] = wf.y;
                warmCurrWords[base + 14u] = 0u;
                warmCurrWords[base + 15u] = 0u;
                uint wSlot;
                InterlockedAdd(counters[CTR_WARM_WRITTEN], 1u, wSlot);
                if (wSlot < params.constraintCapacity)
                    warmSlotsOut[wSlot] = at;
                break;
            }
#else
            InterlockedCompareExchange(warmCurr[at].keyLo, 0u, lo, was);
            if (was == 0u)
            {
                float3 normal = detUnpackNormal(c.normal);
                float3 t1 = perp(normal);
                float3 worldFric = s.friction.x * t1 + s.friction.y * detCross(t1, normal);
                warmCurr[at].keyHi = hi;
                warmCurr[at].packedNormal = c.normal;
                warmCurr[at].twistMeta = (detF32ToF16(s.twist) & 0xFFFFu) | (count << 16u);
                warmCurr[at].normalImp = (count == 1u) ? float4(s.normal.x, s.rolling) : s.normal;
                warmCurr[at].pairIds = meta.pairIds;
                warmCurr[at].worldFric = uint4(detPackHalves(float4(worldFric, 0.0)), 0u, 0u);
                uint wSlot;
                InterlockedAdd(counters[CTR_WARM_WRITTEN], 1u, wSlot);
                if (wSlot < params.constraintCapacity)
                    warmSlotsOut[wSlot] = at;
                break;
            }
#endif
            at = (at + 1u) & params.warmMask;
        }
    }

    // Spread unrest to frozen neighbors and wake sleeping bodies via InterlockedOr (deterministic!).
    if (totalImp > 0.0)
    {
        uint fA = bodies[meta.bodyA].flags;
        uint fB = bodies[meta.bodyB].flags;
        if ((fA & BODY_ASLEEP) != 0u)
        {
            uint prev;
            InterlockedOr(tileMap[bodyStillAt(meta.bodyA)], THAWED, prev);
            if ((prev & THAWED) == 0u)
            {
                uint slot;
                InterlockedAdd(counters[CTR_WAKES], 1u, slot);
                if (slot < MOST_WAKES)
                    auxU13[slot] = meta.bodyA;
            }
        }
        if ((fB & BODY_ASLEEP) != 0u)
        {
            uint prev;
            InterlockedOr(tileMap[bodyStillAt(meta.bodyB)], THAWED, prev);
            if ((prev & THAWED) == 0u)
            {
                uint slot;
                InterlockedAdd(counters[CTR_WAKES], 1u, slot);
                if (slot < MOST_WAKES)
                    auxU13[slot] = meta.bodyB;
            }
        }
        uint stA = tileMap[bodyStillAt(meta.bodyA)];
        uint stB = tileMap[bodyStillAt(meta.bodyB)];
        if ((stA & IS_FROZEN) != 0u && (stB & IS_MOVING) != 0u)
            InterlockedOr(tileMap[bodyStillAt(meta.bodyA)], NEAR_MOVING);
        if ((stB & IS_FROZEN) != 0u && (stA & IS_MOVING) != 0u)
            InterlockedOr(tileMap[bodyStillAt(meta.bodyB)], NEAR_MOVING);
    }

    // Record hit events for shapes requesting them.
    if ((c.info & CONSTRAINT_HIT_EVENTS) != 0u)
    {
        float4 relVel = detUnpackHalves(loadFriction(mi).relativeVelocity);
        float speed = params.hitThreshold;
        uint hit = ~0u;
        for (uint k = 0u; k < count; ++k)
        {
            if (-relVel[k] > speed && s.totalNormal[k] > 0.0)
            {
                speed = -relVel[k];
                hit = k;
            }
        }
        if (hit != ~0u)
        {
            uint slot;
            InterlockedAdd(counters[CTR_HITS], 1u, slot);
            if (slot < MOST_HITS)
            {
                float3 rA, rB;
                anchorsOf(c, unpackContacts(c, 0.0), hit, rA, rB);
                State sa = solverStates[c.bodyA];
                State sb = solverStates[c.bodyB];
                float3 pt = 0.5 * (bodies[meta.bodyA].center + sa.dp + rA + bodies[meta.bodyB].center + sb.dp + rB);
                Hit h = (Hit)0;
                h.shapeA = meta.shapeA;
                h.shapeB = meta.shapeB;
                h.speed = speed;
                h.bodyA = meta.bodyA;
                h.pointBodyB = float4(pt, asfloat(meta.bodyB));
                h.normalPad = float4(detUnpackNormal(c.normal), 0.0);
                hitsOut[slot] = h;
            }
        }
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void storeCpuImpulses(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint mi = counters[CTR_CONSTRAINTS] + i;
    if (mi >= params.constraintCapacity)
    {
        cpuImpulsesOut[i] = (CpuImpulse)0;
        return;
    }
    float3 normal = detUnpackNormal(loadConstraint(mi).normal);
    float3 t1 = perp(normal);
    Impulses s = loadImpulses(mi);
    CpuImpulse r = (CpuImpulse)0;
    r.frictionTwist = float4(s.friction.x * t1 + s.friction.y * detCross(t1, normal), s.twist);
    r.rollingPad = float4(s.rolling, 0.0);
    r.normal = s.normal;
    r.totalNormal = s.totalNormal;
    r.normalVelocity = detUnpackHalves(loadFriction(mi).relativeVelocity);
    cpuImpulsesOut[i] = r;
}
