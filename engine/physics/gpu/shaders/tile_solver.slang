// Deterministic Tile-LDS TGS-Soft solver (replaces solve_regions.slang & color_contacts.slang).
// 1 workgroup = 64 threads = 1 tile of 64 spatially-sorted active bodies (4 KB LDS!).
// Total LDS < 9 KB (well under WebGPU's 16,384 B limit).
// Excess intra-tile contacts (> K_LDS_CONTACTS = 192) spill cleanly into boundaryList[].
// Executes 2 fused Box3D substeps per launch (4 substeps in 2 launches!) with inline apply+zero
// of fixed-point modular boundaryDelta[].
#include "contact_constraints.slang"

// --- Tile count clamping & scatter ---

// Deterministic whole-tile spill: if raw > K_LDS_CONTACTS, set clamped = 0 so ALL contacts
// of that dense tile spill cleanly to boundaryList[] (zero thread-scheduling race!).
[shader("compute")]
[numthreads(64, 1, 1)]
void prepTileScan(uint t : SV_DispatchThreadID)
{
    uint tileCount = counters[CTR_TILES];
    if (t < tileCount)
    {
        uint raw = tileMap[tileCountAt(t)];
        uint clamped = raw <= K_LDS_CONTACTS ? raw : 0u;
        grid[t] = clamped;
        tileMap[tileClampedAt(t)] = clamped;
    }
}

// After scanBlocks/addBlockOffsets on grid[0..tileCount), write tile offsets back into tileMap.
[shader("compute")]
[numthreads(64, 1, 1)]
void storeTileOffsets(uint t : SV_DispatchThreadID)
{
    uint tileCount = counters[CTR_TILES];
    if (t < tileCount)
    {
        tileMap[tileOffsetAt(t)] = grid[t];
        tileMap[tileCursorAt(t)] = 0u;
    }
}

// Scatter intraRaw[] into per-tile contiguous intraContacts[]; whole dense tiles (> K_LDS_CONTACTS)
// spill deterministically to boundaryList[].
[shader("compute")]
[numthreads(64, 1, 1)]
void scatterIntraContacts(uint i : SV_DispatchThreadID)
{
    if (i >= min(counters[CTR_INTRA_RAW], params.constraintCapacity))
        return;
    uint mi = lists[params.offIntraRaw + 2u * i];
    uint tile = lists[params.offIntraRaw + 2u * i + 1u];
    if (tileMap[tileClampedAt(tile)] > 0u)
    {
        uint localSlot;
        InterlockedAdd(tileMap[tileCursorAt(tile)], 1u, localSlot);
        intraContacts[tileMap[tileOffsetAt(tile)] + localSlot] = mi;
    }
    else
    {
        // Spill whole dense tile cleanly to fixed-point boundary Jacobi solver (zero race!).
        Constraint c = loadConstraint(mi);
        c.info |= CONSTRAINT_BOUNDARY;
        storeConstraint(mi, c);
        uint bSlot;
        InterlockedAdd(counters[CTR_BOUNDARY], 1u, bSlot);
        if (bSlot < params.constraintCapacity)
            lists[params.offBoundaryList + bSlot] = mi;
        if ((c.info & CONSTRAINT_DYNAMIC_A) != 0u)
            InterlockedAdd(tileMap[boundaryDegAt(c.bodyA)], 1u);
        if ((c.info & CONSTRAINT_DYNAMIC_B) != 0u)
            InterlockedAdd(tileMap[boundaryDegAt(c.bodyB)], 1u);
    }
}

// --- Tile LDS Prep: collision-free 64-bit canonical bitonic sort + deterministic 16-color bitmask graph coloring ---

groupshared uint s_ids[K_LDS_CONTACTS];
groupshared uint s_sortLo[512];
groupshared uint s_sortHi[512];
groupshared uint s_sortVal[512];
groupshared uint s_bodyMask[64];
groupshared uint s_pairBody[K_LDS_CONTACTS];  // packed: low 16 = (bodyA % 64) | (dynA << 6), high 16 = (bodyB % 64) | (dynB << 6)
groupshared uint s_colorCount[TILE_COLOR_COUNT];
groupshared uint s_colorStarts[TILE_COLOR_COUNT + 1u];
groupshared uint s_colorCursor[TILE_COLOR_COUNT];
groupshared uint s_assignColor[K_LDS_CONTACTS];

// 1 workgroup (64 threads) per tile. Uses contactMeta in contactData (u8) for collision-free (shapeA, shapeB) sort key.

[shader("compute")]
[numthreads(64, 1, 1)]
void prepTiles(uint tile : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint count = tileMap[tileClampedAt(tile)];
    uint baseOff = tileMap[tileOffsetAt(tile)];
    if (tid < TILE_COLOR_COUNT)
    {
        s_colorCount[tid] = 0u;
        s_colorCursor[tid] = 0u;
    }
    if (count == 0u)
    {
        if (tid <= TILE_COLOR_COUNT)
            grid[tile * 17u + tid] = 0u;
        return;
    }
    s_bodyMask[tid] = 0u;

    // Adaptive power-of-2 bitonic sort size (avoids 512-elem sort on small tiles).
    uint sortN = count <= 1u ? 1u : count <= 16u ? 16u : count <= 32u ? 32u : count <= 64u ? 64u : count <= 128u ? 128u : count <= 256u ? 256u : 512u;

    // Load up to 512 intra contacts and pad to sortN with exact 64-bit (lo, hi) canonical pair key.
    for (uint k = tid; k < sortN; k += 64u)
    {
        if (k < count)
        {
            uint mi = intraContacts[baseOff + k];
            ContactMeta meta = loadContactMeta(mi);
            s_sortLo[k] = min(meta.shapeA, meta.shapeB);
            s_sortHi[k] = max(meta.shapeA, meta.shapeB);
            s_sortVal[k] = mi;
        }
        else
        {
            s_sortLo[k] = 0xFFFFFFFFu;
            s_sortHi[k] = 0xFFFFFFFFu;
            s_sortVal[k] = 0xFFFFFFFFu;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Collision-free 64-bit adaptive bitonic sort in LDS (100% independent of mi and wave size!).
    if (sortN > 1u)
    {
        for (uint size = 2u; size <= sortN; size <<= 1u)
        {
            for (uint stride = size >> 1u; stride > 0u; stride >>= 1u)
            {
                for (uint idx = tid; idx < (sortN >> 1u); idx += 64u)
                {
                    uint pos = ((idx / stride) * (stride << 1u)) + (idx & (stride - 1u));
                    uint partner = pos + stride;
                    bool ascending = ((pos & size) == 0u);
                    uint lo0 = s_sortLo[pos], lo1 = s_sortLo[partner];
                    uint hi0 = s_sortHi[pos], hi1 = s_sortHi[partner];
                    bool gt = (lo0 > lo1) || (lo0 == lo1 && hi0 > hi1);
                    bool lt = (lo0 < lo1) || (lo0 == lo1 && hi0 < hi1);
                    bool swap = ascending ? gt : lt;
                    if (swap)
                    {
                        uint v0 = s_sortVal[pos], v1 = s_sortVal[partner];
                        s_sortLo[pos] = lo1;
                        s_sortLo[partner] = lo0;
                        s_sortHi[pos] = hi1;
                        s_sortHi[partner] = hi0;
                        s_sortVal[pos] = v1;
                        s_sortVal[partner] = v0;
                    }
                }
                GroupMemoryBarrierWithGroupSync();
            }
        }
    }

    // Parallel preload of (bodyA, bodyB, dynA, dynB) across all 64 threads so thread 0 does ZERO VRAM reads!
    for (uint k = tid; k < count; k += 64u)
    {
        Constraint c = loadConstraint(s_sortVal[k]);
        uint dynA = (c.info & CONSTRAINT_DYNAMIC_A) != 0u ? 64u : 0u;
        uint dynB = (c.info & CONSTRAINT_DYNAMIC_B) != 0u ? 64u : 0u;
        uint lA = dynA != 0u ? (c.bodyA % TILE_SIZE) : 0u;
        uint lB = dynB != 0u ? (c.bodyB % TILE_SIZE) : 0u;
        s_pairBody[k] = (lA | dynA) | ((lB | dynB) << 16u);
    }
    GroupMemoryBarrierWithGroupSync();

    // Deterministic 16-color conflict-free bitmask graph coloring on thread 0 purely in LDS.
    // All 16 colors (bits 0..15) are parallel conflict-free; any rare overflow spills to boundaryList[].
    if (tid == 0u)
    {
        for (uint k = 0u; k < count; ++k)
        {
            uint pb = s_pairBody[k];
            uint aTag = pb & 0xFFFFu;
            uint bTag = pb >> 16u;
            bool dynA = (aTag & 64u) != 0u;
            bool dynB = (bTag & 64u) != 0u;
            uint lA = aTag & 63u;
            uint lB = bTag & 63u;
            uint used = (dynA ? s_bodyMask[lA] : 0u) | (dynB ? s_bodyMask[lB] : 0u);
            uint avail = (~used) & 0xFFFFu;  // all 16 colors conflict-free parallel
            if (avail != 0u)
            {
                uint col = firstbitlow(avail);
                uint bit = 1u << col;
                if (dynA) s_bodyMask[lA] |= bit;
                if (dynB) s_bodyMask[lB] |= bit;
                s_assignColor[k] = col;
                s_colorCount[col] += 1u;
            }
            else
            {
                s_assignColor[k] = TILE_COLOR_COUNT;  // sentinel: spill to boundaryList[]
            }
        }
        uint run = 0u;
        for (uint col = 0u; col < TILE_COLOR_COUNT; ++col)
        {
            s_colorStarts[col] = run;
            run += s_colorCount[col];
        }
        s_colorStarts[TILE_COLOR_COUNT] = run;
        uint spillCursor = run;
        for (uint k = 0u; k < count; ++k)
        {
            uint col = s_assignColor[k];
            if (col < TILE_COLOR_COUNT)
            {
                uint dst = s_colorStarts[col] + s_colorCursor[col]++;
                s_ids[dst] = s_sortVal[k];
            }
            else
            {
                s_ids[spillCursor++] = s_sortVal[k];
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Write color-ordered kept intra contact indices, spill overflow to boundaryList[],
    // and store per-tile color start table (into grid[tile*17 + c]).
    uint kept = s_colorStarts[TILE_COLOR_COUNT];
    for (uint k = tid; k < kept; k += 64u)
        intraContacts[baseOff + k] = s_ids[k];
    for (uint k = kept + tid; k < count; k += 64u)
    {
        uint mi = s_ids[k];
        Constraint c = loadConstraint(mi);
        c.info |= CONSTRAINT_BOUNDARY;
        storeConstraint(mi, c);
        uint bSlot;
        InterlockedAdd(counters[CTR_BOUNDARY], 1u, bSlot);
        if (bSlot < params.constraintCapacity)
            lists[params.offBoundaryList + bSlot] = mi;
        if ((c.info & CONSTRAINT_DYNAMIC_A) != 0u)
            InterlockedAdd(tileMap[boundaryDegAt(c.bodyA)], 1u);
        if ((c.info & CONSTRAINT_DYNAMIC_B) != 0u)
            InterlockedAdd(tileMap[boundaryDegAt(c.bodyB)], 1u);
    }
    if (tid <= TILE_COLOR_COUNT)
        grid[tile * 17u + tid] = s_colorStarts[tid];
    if (tid == 0u)
        tileMap[tileClampedAt(tile)] = kept;
}

// --- Tile-LDS Fused Substep Kernel ---
// 64 bodies in 4 KB LDS + <= 256 intra contact IDs (1 KB) = ~5.5 KB total LDS!

groupshared State s_tileBodies[TILE_SIZE];
groupshared uint s_tileFlags[TILE_SIZE];
groupshared float s_dqW[TILE_SIZE];
groupshared uint s_subIds[K_LDS_CONTACTS];
groupshared uint s_subColors[TILE_COLOR_COUNT + 1u];

#ifdef FALCON_WGSL
#define TILE_START(c) fxUniformLoad(s_subColors[c])
#else
#define TILE_START(c) s_subColors[c]
#endif

void loadTileAndApplyWarm(uint tile, uint tid, bool applyBoundary)
{
    uint sortedIdx = tile * TILE_SIZE + tid;
    uint bodyId = sortedIdx < params.bodyStride ? tileMap[sortedToBodyAt(sortedIdx)] : NO_TILE;
    State st = solverStates[sortedIdx];
    s_tileBodies[tid] = st;
    s_dqW[tid] = detSqrt(max(0.0, 1.0 - detDot(st.dq, st.dq)));
    if (bodyId != NO_TILE)
        s_tileFlags[tid] = masses[bodyId].flags;
    else
        s_tileFlags[tid] = 0u;

    uint count = tileMap[tileClampedAt(tile)];
    uint baseOff = tileMap[tileOffsetAt(tile)];
    for (uint k = tid; k < count; k += 64u)
        s_subIds[k] = intraContacts[baseOff + k];
    if (tid <= TILE_COLOR_COUNT)
        s_subColors[tid] = grid[tile * 17u + tid];
    GroupMemoryBarrierWithGroupSync();

    if (applyBoundary && bodyId != NO_TILE)
    {
        BoundaryDelta bd = boundaryDelta[sortedIdx];
        s_tileBodies[tid].v += fromFixed32(int3(bd.dvx, bd.dvy, bd.dvz));
        s_tileBodies[tid].w += fromFixed32(int3(bd.dwx, bd.dwy, bd.dwz));
        BoundaryDelta zero = (BoundaryDelta)0;
        boundaryDelta[sortedIdx] = zero;
    }
}

void tileIntegrateVelocities(uint tile, uint tid)
{
    uint sortedIdx = tile * TILE_SIZE + tid;
    uint bodyId = sortedIdx < params.bodyStride ? tileMap[sortedToBodyAt(sortedIdx)] : NO_TILE;
    if (bodyId == NO_TILE)
        return;
    uint flags = s_tileFlags[tid];
    if ((flags & BODY_DYNAMIC) == 0u || (flags & BODY_FROZEN) != 0u)
        return;
    BodyProps p = bodyProps[bodyId];
    float h = params.h;
    float3 v = s_tileBodies[tid].v;
    float3 w = s_tileBodies[tid].w;
    float gravityScale = p.invMass > 0.0 ? p.gravityScale : 0.0;
    v = h * p.invMass * p.force + h * gravityScale * params.gravity + v * detRcp(1.0 + h * p.linearDamping);
    w = h * mulSym(inertiaOf(masses[bodyId]), p.torque) + w * detRcp(1.0 + h * p.angularDamping);

    if ((flags & BODY_GYROSCOPIC) != 0u)
    {
        float4 q = mulQuat(float4(s_tileBodies[tid].dq, s_dqW[tid]), bodies[bodyId].q);
        float3 o = invRotate(q, w);
        Sym3 I = { p.ixx, p.ixy, p.ixz, p.iyy, p.iyz, p.izz };
        float3 Io = mulSym(I, o);
        float3 b = h * detCross(o, Io);
        float3 c0 = float3(I.xx + h * (o.y * I.xz - o.z * I.xy), I.xy + h * (o.z * I.xx - o.x * I.xz - Io.z),
                           I.xz + h * (o.x * I.xy - o.y * I.xx + Io.y));
        float3 c1 = float3(I.xy + h * (o.y * I.yz - o.z * I.yy + Io.z), I.yy + h * (o.z * I.xy - o.x * I.yz),
                           I.yz + h * (o.x * I.yy - o.y * I.xy - Io.x));
        float3 c2 = float3(I.xz + h * (o.y * I.zz - o.z * I.yz - Io.y), I.yz + h * (o.z * I.xz - o.x * I.zz + Io.x),
                           I.zz + h * (o.x * I.yz - o.y * I.xz));
        float det = detDot(c0, detCross(c1, c2));
        float inv = abs(det) > TINY ? detRcp(det) : 0.0;
        o -= inv * float3(detDot(b, detCross(c1, c2)), detDot(c0, detCross(b, c2)), detDot(c0, detCross(c1, b)));
        w = rotate(q, o);
    }
    s_tileBodies[tid].v = v;
    s_tileBodies[tid].w = w;
}

void tileSolveOneConstraint(uint mi, bool isRelax)
{
    Constraint c = loadConstraint(mi);
    bool dynA = (c.info & CONSTRAINT_DYNAMIC_A) != 0u;
    bool dynB = (c.info & CONSTRAINT_DYNAMIC_B) != 0u;
    State a = dynA ? s_tileBodies[c.bodyA % TILE_SIZE] : solverStates[c.bodyA];
    State b = dynB ? s_tileBodies[c.bodyB % TILE_SIZE] : solverStates[c.bodyB];
    float4 dqA = dynA ? float4(a.dq, s_dqW[c.bodyA % TILE_SIZE]) : turnOf(a);
    float4 dqB = dynB ? float4(b.dq, s_dqW[c.bodyB % TILE_SIZE]) : turnOf(b);
    Impulses held = loadImpulses(mi);
    float3 dvA, dwA, dvB, dwB;
    if (isRelax)
    {
        FrictionConstraint f = loadFriction(mi);
        relaxBodies(c, f, held, a, b, dqA, dqB, 1.0, dvA, dwA, dvB, dwB);
    }
    else
    {
        pushBodies(c, held, a, b, dqA, dqB, 1.0, dvA, dwA, dvB, dwB);
    }
    storeImpulses(mi, held);
    if (dynA)
    {
        s_tileBodies[c.bodyA % TILE_SIZE].v = a.v;
        s_tileBodies[c.bodyA % TILE_SIZE].w = a.w;
    }
    if (dynB)
    {
        s_tileBodies[c.bodyB % TILE_SIZE].v = b.v;
        s_tileBodies[c.bodyB % TILE_SIZE].w = b.w;
    }
}

void tileSolvePhase(uint tile, uint tid, bool isRelax)
{
    if (TILE_START(TILE_COLOR_COUNT) == 0u)
        return;
    // All 16 colors are conflict-free parallel passes (overflow spilled cleanly to boundaryList[]).
    for (uint col = 0u; col < TILE_COLOR_COUNT; ++col)
    {
        uint begin = TILE_START(col);
        uint end = TILE_START(col + 1u);
        if (begin < end)
        {
            for (uint k = begin + tid; k < end; k += 64u)
                tileSolveOneConstraint(s_subIds[k], isRelax);
        }
        GroupMemoryBarrierWithGroupSync();
    }
}

// push.start = substep index (0..subStepCount-1), push.a = half-step mode (1 = integrate+warm+push, 2 = consumeBoundary+move+relax)
[shader("compute")]
[numthreads(64, 1, 1)]
void tileSubstep(uint tile : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint sortedIdx = tile * TILE_SIZE + tid;
    uint bodyId = sortedIdx < params.bodyStride ? tileMap[sortedToBodyAt(sortedIdx)] : NO_TILE;
    if (push.a == 2u)
    {
        loadTileAndApplyWarm(tile, tid, true);
        GroupMemoryBarrierWithGroupSync();
        if (bodyId != NO_TILE && (s_tileFlags[tid] & BODY_FROZEN) == 0u)
        {
            float3 capDV, capDW;
            s_dqW[tid] = moveBodyState(s_tileFlags[tid], s_tileBodies[tid], capDV, capDW);
            if ((s_tileFlags[tid] & BODY_DYNAMIC) == 0u)
            {
                State ks = s_tileBodies[tid];
                ks.invMass = 0.0;
                ks.i0 = 0u;
                ks.i1 = 0u;
                ks.i2 = 0u;
                solverStates[params.bodyStride + bodyId] = ks;
            }
        }
        GroupMemoryBarrierWithGroupSync();

        tileSolvePhase(tile, tid, true);  // relax (no bias, rolling, twist, friction)

        GroupMemoryBarrierWithGroupSync();
        if (bodyId != NO_TILE && (s_tileFlags[tid] & BODY_FROZEN) == 0u)
        {
            solverStates[sortedIdx] = s_tileBodies[tid];
            masses[bodyId].flags = s_tileFlags[tid];
        }
        return;
    }

    loadTileAndApplyWarm(tile, tid, false);
    tileIntegrateVelocities(tile, tid);
    GroupMemoryBarrierWithGroupSync();

    // Apply boundary + intra-tile warm-start AFTER gravity/damping on EVERY substep
    // (exact Box3D TGS-Soft warm-start carry-over across substeps 0..subCount-1).
    if (bodyId != NO_TILE && (s_tileFlags[tid] & BODY_DYNAMIC) != 0u)
    {
        BoundaryDelta bd = boundaryDelta[sortedIdx];
        s_tileBodies[tid].v += fromFixed32(int3(bd.dvx, bd.dvy, bd.dvz));
        s_tileBodies[tid].w += fromFixed32(int3(bd.dwx, bd.dwy, bd.dwz));
        BoundaryDelta zero = (BoundaryDelta)0;
        boundaryDelta[sortedIdx] = zero;
    }
    GroupMemoryBarrierWithGroupSync();
    if (TILE_START(TILE_COLOR_COUNT) != 0u)
    {
        // All 16 colors are conflict-free parallel passes (zero tid == 0u branch!).
        for (uint col = 0u; col < TILE_COLOR_COUNT; ++col)
        {
            uint begin = TILE_START(col);
            uint end = TILE_START(col + 1u);
            if (begin < end)
            {
                for (uint k = begin + tid; k < end; k += 64u)
                {
                    uint mi = s_subIds[k];
                    Constraint c = loadConstraint(mi);
                    bool dynA = (c.info & CONSTRAINT_DYNAMIC_A) != 0u;
                    bool dynB = (c.info & CONSTRAINT_DYNAMIC_B) != 0u;
                    State a = dynA ? s_tileBodies[c.bodyA % TILE_SIZE] : solverStates[c.bodyA];
                    State b = dynB ? s_tileBodies[c.bodyB % TILE_SIZE] : solverStates[c.bodyB];
                    float3 dvA, dwA, dvB, dwB;
                    computeWarmDelta(c, loadFriction(mi), loadImpulses(mi), a, b, dvA, dwA, dvB, dwB);
                    if (dynA) { s_tileBodies[c.bodyA % TILE_SIZE].v += dvA; s_tileBodies[c.bodyA % TILE_SIZE].w += dwA; }
                    if (dynB) { s_tileBodies[c.bodyB % TILE_SIZE].v += dvB; s_tileBodies[c.bodyB % TILE_SIZE].w += dwB; }
                }
            }
            GroupMemoryBarrierWithGroupSync();
        }
    }

    tileSolvePhase(tile, tid, false);  // push (soft bias, no friction)

    GroupMemoryBarrierWithGroupSync();
    if (bodyId != NO_TILE)
        solverStates[sortedIdx] = s_tileBodies[tid];
}
