// Deterministic active-body compaction, 8-bit 4-pass Blelloch-scanned Morton radix sort,
// tile-sorted state gather, and hash cell directory construction (replaces sort_regions.slang).
// Wave-size independent, zero serial O(64) loops, <= 8 read + <= 8 write storage buffers.
#include "physics_types.slang"

[[vk::binding(13, 0)]] RWStructuredBuffer<uint> awakeBodies : register(u13);
[[vk::binding(14, 0)]] RWStructuredBuffer<Aabb> cellEntries : register(u14);

static const uint RADIX = 256u;
static const uint SORT_GROUP = 256u;

groupshared uint s_scan[256];
groupshared uint s_hist[256];
groupshared uint s_digits[256];
groupshared uint s_key[256];
groupshared uint s_id[256];

DEFINE_GROUP_SCAN_FUNC(scan256, s_scan, 256u)

uint spreadBits6(uint x)
{
    x = (x | (x << 8)) & 0x0000F00Fu;
    x = (x | (x << 4)) & 0x000C30C3u;
    return (x | (x << 2)) & 0x00249249u;
}

uint spread2Bits3(uint x)
{
    return ((x & 4u) << 2u) | ((x & 2u) << 1u) | (x & 1u);
}

uint mortonKeyOf(float3 p)
{
    // Fine <= 0.5m cells so touching rubble stays in the same 64-body tile even when cellSize is large.
    // 24-bit hierarchical Morton (3 radix passes): top 6 bits = 8x8 XZ 32m super-blocks (256m span),
    // bottom 18 bits = 64x64x64 3D Morton inside each super-block.
    float invM = max(params.invCellSize, 2.0);
    uint ux = uint(int(floor(p.x * invM)) + 256) & 511u;
    uint uy = uint(int(floor(p.y * invM)) + 32) & 63u;
    uint uz = uint(int(floor(p.z * invM)) + 256) & 511u;
    uint superBlock = spread2Bits3(ux >> 6u) | (spread2Bits3(uz >> 6u) << 1u);
    uint local = spreadBits6(ux & 63u) | (spreadBits6(uy) << 1u) | (spreadBits6(uz & 63u) << 2u);
    return (superBlock << 18u) | local;
}

// Clear tileMap[bodyToSorted] for all bodies before compaction.
[shader("compute")]
[numthreads(64, 1, 1)]
void clearTileMap(uint id : SV_DispatchThreadID)
{
    if (id < push.count)
    {
        tileMap[bodyToSortedAt(id)] = NO_TILE;
        tileMap[sortedToBodyAt(id)] = NO_TILE;
    }
}

// Deterministic Blelloch prefix-sum compaction of active (awake & non-frozen dynamic) bodies.
// Preserves ascending awake-list order for tie-breaking when two bodies share a Morton cell.
[shader("compute")]
[numthreads(256, 1, 1)]
void compactActive(uint groupId : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint i = groupId * SORT_GROUP + tid;
    bool isActive = false;
    uint id = 0u;
    uint flags = 0u;
    if (i < push.count)
    {
        id = awakeBodies[i];
        flags = bodies[id].flags;
        // Dynamic & not frozen (or any awake body that hasn't frozen yet).
        isActive = (flags & BODY_AWAKE) != 0u && (flags & (BODY_STATIC | BODY_ASLEEP | BODY_FROZEN)) == 0u;
    }
    uint total = 0u;
    uint localOffset = scan256(isActive ? 1u : 0u, tid, total);
    if (tid == 0u && total > 0u)
    {
        uint base = 0u;
        InterlockedAdd(counters[CTR_ACTIVE], total, base);
        s_hist[0] = base;
    }
    GroupMemoryBarrierWithGroupSync();
    if (isActive)
    {
        uint slot = s_hist[0] + localOffset;
        lists[params.offSortIds + slot] = id;
        lists[params.offSortKeys + slot] = mortonKeyOf(bodies[id].center);
        lists[params.offActiveIds + slot] = id;
    }
}

// Also wait: for 100% deterministic compaction order across workgroups, write per-group count first?
// YES! InterlockedAdd across workgroups could reorder active bodies before sorting, so we use
// a deterministic 2-pass compact: countActiveGroups -> scan -> writeActive.
[shader("compute")]
[numthreads(256, 1, 1)]
void countActiveGroups(uint groupId : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint i = groupId * SORT_GROUP + tid;
    uint active = 0u;
    if (i < push.count)
    {
        uint id = awakeBodies[i];
        uint flags = bodies[id].flags;
        active = ((flags & BODY_AWAKE) != 0u && (flags & (BODY_STATIC | BODY_ASLEEP | BODY_FROZEN)) == 0u) ? 1u : 0u;
    }
    uint total = 0u;
    scan256(active, tid, total);
    if (tid == 0u)
        grid[groupId] = total;
}

// Blelloch prefix sum over grid[start .. start + count), writing per-block sums to grid[a + block].
[shader("compute")]
[numthreads(256, 1, 1)]
void scanBlocks(uint block : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint idx = block * SORT_GROUP + tid;
    uint val = idx < push.count ? grid[push.start + idx] : 0u;
    uint total = 0u;
    uint prefix = scan256(val, tid, total);
    if (idx < push.count)
        grid[push.start + idx] = prefix;
    if (tid == 0u && push.a != 0xFFFFFFFFu)
        grid[push.a + block] = total;
}

// Add upper-level block offset back into grid[start .. start + count).
[shader("compute")]
[numthreads(256, 1, 1)]
void addBlockOffsets(uint block : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint idx = block * SORT_GROUP + tid;
    if (idx < push.count)
        grid[push.start + idx] += grid[push.a + block];
}

// Second pass of deterministic compaction: exact ascending awakeBodies order!
[shader("compute")]
[numthreads(256, 1, 1)]
void scatterActive(uint groupId : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint i = groupId * SORT_GROUP + tid;
    uint id = 0u;
    bool isActive = false;
    if (i < push.count)
    {
        id = awakeBodies[i];
        uint flags = bodies[id].flags;
        isActive = (flags & BODY_AWAKE) != 0u && (flags & (BODY_STATIC | BODY_ASLEEP | BODY_FROZEN)) == 0u;
    }
    uint total = 0u;
    uint localOffset = scan256(isActive ? 1u : 0u, tid, total);
    if (isActive)
    {
        uint slot = grid[groupId] + localOffset;
        lists[params.offSortIds + slot] = id;
        lists[params.offSortKeys + slot] = mortonKeyOf(bodies[id].center);
    }
    if (groupId == push.a - 1u && tid == 0u)
    {
        uint activeCount = grid[groupId] + total;
        counters[CTR_ACTIVE] = activeCount;
        counters[CTR_TILES] = (activeCount + TILE_SIZE - 1u) / TILE_SIZE;
    }
}

// --- 8-bit 4-pass Blelloch-scanned radix sort (RADIX = 256) ---
// push: count = activeCount (or 0 => read counters[CTR_ACTIVE]), start = bitShift (0,8,16,24), a = numGroups, b = copy (0/1)

uint radixKeyOffset(uint copy) { return params.offSortKeys + copy * params.bodyStride; }
uint radixIdOffset(uint copy) { return params.offSortIds + copy * params.bodyStride; }

[shader("compute")]
[numthreads(256, 1, 1)]
void radixHistogram(uint groupId : SV_GroupID, uint tid : SV_GroupIndex)
{
    s_hist[tid] = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint n = counters[CTR_ACTIVE];
    uint i = groupId * SORT_GROUP + tid;
    if (i < n)
    {
        uint key = lists[radixKeyOffset(push.b) + i];
        uint digit = (key >> push.start) & 255u;
        InterlockedAdd(s_hist[digit], 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    // Column-major layout: digit * numGroups + groupId so scanning yields global stable offsets.
    grid[tid * push.a + groupId] = s_hist[tid];
}

[shader("compute")]
[numthreads(256, 1, 1)]
void radixScatter(uint groupId : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint n = counters[CTR_ACTIVE];
    uint i = groupId * SORT_GROUP + tid;
    bool valid = i < n;
    uint key = valid ? lists[radixKeyOffset(push.b) + i] : 0u;
    uint id = valid ? lists[radixIdOffset(push.b) + i] : NO_TILE;
    uint digit = valid ? ((key >> push.start) & 255u) : 255u;

    // 2-pass 4-bit (16-bin x 16 sub-blocks) stable LDS radix sort + coalesced global scatter.
    for (uint shift4 = 0u; shift4 <= 4u; shift4 += 4u)
    {
        uint nib = (digit >> shift4) & 15u;
        s_scan[tid] = nib;
        GroupMemoryBarrierWithGroupSync();

        uint myNib = tid >> 4u;
        uint subBase = (tid & 15u) << 4u;
        uint cnt = 0u;
        for (uint k = 0u; k < 16u; ++k)
            cnt += (s_scan[subBase + k] == myNib) ? 1u : 0u;

        uint ownBase = tid & ~15u;
        uint localRank = 0u;
        for (uint k = ownBase; k < tid; ++k)
            localRank += (s_scan[k] == nib) ? 1u : 0u;

        GroupMemoryBarrierWithGroupSync();
        uint dummyTotal = 0u;
        uint pref = scan256(cnt, tid, dummyTotal);
        s_hist[tid] = pref;
        GroupMemoryBarrierWithGroupSync();

        uint dst = s_hist[(nib << 4u) | (tid >> 4u)] + localRank;
        s_key[dst] = key;
        s_id[dst] = id;
        s_digits[dst] = digit;
        GroupMemoryBarrierWithGroupSync();

        key = s_key[tid];
        id = s_id[tid];
        digit = s_digits[tid];
        GroupMemoryBarrierWithGroupSync();
    }

    if (tid == 0u || s_digits[tid] != s_digits[tid - 1u])
        s_hist[s_digits[tid]] = tid;
    GroupMemoryBarrierWithGroupSync();

    if (id != NO_TILE)
    {
        uint rank = tid - s_hist[digit];
        uint to = grid[digit * push.a + groupId] + rank;
        lists[radixKeyOffset(1u - push.b) + to] = key;
        lists[radixIdOffset(1u - push.b) + to] = id;
    }
}

// Gather active bodies into tile-sorted solverStates[], write tileMap[], and zero per-tile counters.
// Note: 3 passes (0,8,16) for 24-bit Morton leave sorted output in copy 1!
[shader("compute")]
[numthreads(64, 1, 1)]
void gatherSortedAndReset(uint s : SV_DispatchThreadID)
{
    uint activeCount = counters[CTR_ACTIVE];
    uint tileCount = counters[CTR_TILES];
    if (s < tileCount)
    {
        tileMap[tileCountAt(s)] = 0u;
        tileMap[tileOffsetAt(s)] = 0u;
        tileMap[tileCursorAt(s)] = 0u;
        tileMap[tileClampedAt(s)] = 0u;
    }
    if (s >= activeCount)
        return;
    uint id = lists[radixIdOffset(1u) + s];
    tileMap[bodyToSortedAt(id)] = s;       // bodyToSorted[bodyId]
    tileMap[sortedToBodyAt(s)] = id;       // sortedToBody[sortedIdx]
    tileMap[boundaryDegAt(s)] = 0u;       // boundaryDegree[sortedIdx]
    solverStates[s] = states[id];
    BoundaryDelta zero = (BoundaryDelta)0;
    boundaryDelta[s] = zero;
}

// Copy frozen/static/non-active body states to solverStates[bodyStride + bodyId] for read-only access.
[shader("compute")]
[numthreads(64, 1, 1)]
void copyInactiveStates(uint id : SV_DispatchThreadID)
{
    if (id >= push.count)
        return;
    if (tileMap[bodyToSortedAt(id)] == NO_TILE || (bodies[id].flags & BODY_DYNAMIC) == 0u)
    {
        State s = states[id];
        // Frozen/static/asleep bodies have zero effective mass inside the solver.
        if ((bodies[id].flags & BODY_DYNAMIC) == 0u)
        {
            s.invMass = 0.0;
            s.i0 = 0u;
            s.i1 = 0u;
            s.i2 = 0u;
        }
        solverStates[params.bodyStride + id] = s;
    }
}

// --- Active Shape Hash Cell Directory (O(active), zero gridBoxes!) ---

uint sizeBucket(float extent)
{
    return uint(clamp((asint(extent) >> 21) - ((127 - 32) << 2), 1, 255));
}

[shader("compute")]
[numthreads(64, 1, 1)]
void countActiveShapes(uint s : SV_DispatchThreadID)
{
    if (s >= counters[CTR_ACTIVE])
        return;
    uint bodyId = tileMap[sortedToBodyAt(s)];
    if (bodyId == NO_TILE)
        return;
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
        float maxDim = max(size.x, max(size.y, size.z));
        InterlockedAdd(counters[CTR_SIZES + sizeBucket(maxDim)], 1u);
        if (maxDim > params.cellSize)
        {
            uint slot;
            InterlockedAdd(counters[CTR_LARGE], 1u, slot);
            lists[push.start + slot] = id;
            continue;
        }
        int3 cell = cellOfPoint(0.5 * (lower + upper), params.invCellSize);
        uint bucket = hashCellMask(cell, params.gridMask);
        InterlockedAdd(grid[bucket], 1u);
    }
}

// Save counts into grid[gridSize + bucket] right after scan (or before scan in copyCellCounts).
[shader("compute")]
[numthreads(64, 1, 1)]
void clearActiveGrid(uint i : SV_DispatchThreadID)
{
    if (i < push.count)
        grid[i] = 0u;
}

// Scatter active shape entries into contiguous 32B cellEntries[] (aliased to constraints[] during broad-phase).
// Packs exact 30-bit cell tag + 2-bit shape rank into moved so broadActive is sequential & branch-light!
[shader("compute")]
[numthreads(64, 1, 1)]
void placeActiveShapes(uint s : SV_DispatchThreadID)
{
    if (s >= counters[CTR_ACTIVE])
        return;
    uint bodyId = tileMap[sortedToBodyAt(s)];
    if (bodyId == NO_TILE)
        return;
    uint cellSizePow = params.gridMask + 1u;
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
        int3 cell = cellOfPoint(0.5 * (lower + upper), params.invCellSize);
        uint bucket = hashCellMask(cell, params.gridMask);
        uint cursor;
        InterlockedAdd(grid[cellSizePow + bucket], 1u, cursor);
        Aabb entry;
        entry.lowerId = float4(lower, asfloat(id));
        entry.upperMoved = float4(upper, asfloat(packCellTag(cell) | (shapeRankOf(g.type) << 30u)));
        cellEntries[grid[bucket] + cursor] = entry;
    }
}

// Copy scanned start offsets into grid[2*N .. 3*N) or store raw counts for broad-phase lookup.
// Note: After countActiveShapes, call copyCellCounts BEFORE scanning grid[0..N)!
[shader("compute")]
[numthreads(64, 1, 1)]
void copyCellCounts(uint i : SV_DispatchThreadID)
{
    uint N = params.gridMask + 1u;
    if (i < N)
        grid[N + i] = 0u;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void copyFrozenCellCounts(uint i : SV_DispatchThreadID)
{
    uint N = params.frozenGridMask + 1u;
    if (i < N)
    {
        grid[i] = frozenGrid[i];
        frozenGrid[N + i] = 0u;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void storeFrozenOffsets(uint i : SV_DispatchThreadID)
{
    uint N = params.frozenGridMask + 1u;
    if (i < N)
        frozenGrid[i] = grid[i];
}

// Write indirect dispatch arguments for active, tiles, and large shapes.
[shader("compute")]
[numthreads(1, 1, 1)]
void writeSortArgs()
{
    uint active = counters[CTR_ACTIVE];
    uint tiles = counters[CTR_TILES];
    writeDispatchArgs(grid, 0u, 0u);
    counters[CTR_ACTIVE] = active;
    counters[CTR_TILES] = tiles;
}
