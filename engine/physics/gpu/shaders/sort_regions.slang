// Moving bodies along a curve that fills space, and each REGION_SIZE of them are a region: as large as there is
// room between them (what an octree's leaves would be). It is done now and then, so the places may be some steps
// old, and of bodies that are no more or don't move: contacts between regions are solved too, only slower.
// A radix sort, four bits at a time. Blocks of 64 count how many they have of each digit; what is before each
// block's comes from adding those up as the grid's cells are (sumCells).
#include "physics_types.slang"

[[vk::binding(13, 0)]] RWStructuredBuffer<uint> awakeBodies : register(u13);

static const uint LAST_KEY = ~0u;  // (what has no place)
static const uint DIGITS = 16;

uint spread(uint x)  // (each of 10 bits to every third)
{
    x = (x | (x << 16)) & 0x030000FF;
    x = (x | (x << 8)) & 0x0300F00F;
    x = (x | (x << 4)) & 0x030C30C3;
    return (x | (x << 2)) & 0x09249249;
}

// (b: which of the two copies)
uint keyAt(uint copy, uint i)
{
    return (2 * copy + LIST_SORT_KEYS) * params.listStride + i;
}
uint idAt(uint copy, uint i)
{
    return (2 * copy + LIST_SORT_IDS) * params.listStride + i;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void forgetPlaces(uint id : SV_DispatchThreadID)
{
    if (id < push.count)
        bodyColors[3 * params.bodyStride + id] = NO_REGION;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void makeRegionKeys(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint id = awakeBodies[i];
    uint key = LAST_KEY;
    if ((bodies[id].flags & BODY_DYNAMIC) != 0)
    {
        uint3 cell = uint3(int3(floor(bodies[id].p * (0.5 / params.cellSize)))) & 1023;
        key = spread(cell.x) | (spread(cell.y) << 1) | (spread(cell.z) << 2);
    }
    lists[keyAt(0, i)] = key;
    lists[idAt(0, i)] = id;
}

groupshared uint digits[64];
groupshared uint digitCounts[DIGITS];

uint digitOf(uint i)
{
    return i < push.count ? (lists[keyAt(push.b, i)] >> push.start) & (DIGITS - 1) : DIGITS;
}

// (start: which bits. a: how many blocks)
[shader("compute")]
[numthreads(64, 1, 1)]
void countDigits(uint block : SV_GroupID, uint t : SV_GroupIndex)
{
    if (t < DIGITS)
        digitCounts[t] = 0;
    GroupMemoryBarrierWithGroupSync();
    uint digit = digitOf(64 * block + t);
    if (digit < DIGITS)
        InterlockedAdd(digitCounts[digit], 1);
    GroupMemoryBarrierWithGroupSync();
    if (t < DIGITS)
        grid[t * push.a + block] = digitCounts[t];
}

[shader("compute")]
[numthreads(64, 1, 1)]
void moveByDigit(uint block : SV_GroupID, uint t : SV_GroupIndex)
{
    uint from = 64 * block + t;
    digits[t] = digitOf(from);
    GroupMemoryBarrierWithGroupSync();
    uint digit = digits[t];
    if (digit == DIGITS)
        return;
    uint before = 0;
    for (uint k = 0; k < t; ++k)
        before += digits[k] == digit ? 1 : 0;
    uint cell = digit * push.a + block;
    uint cells = (DIGITS * push.a + 256) & ~255u, tops = cells + (cells >> 8);
    uint to = grid[cell] + grid[cells + (cell >> 8)] + grid[tops + (cell >> 16)] + before;
    lists[keyAt(1 - push.b, to)] = lists[keyAt(push.b, from)];
    lists[idAt(1 - push.b, to)] = lists[idAt(push.b, from)];
}

[shader("compute")]
[numthreads(64, 1, 1)]
void takePlaces(uint place : SV_DispatchThreadID)
{
    if (place >= params.regionCount * REGION_SIZE)
        return;
    uint id = NO_REGION;
    if (place < push.count && lists[keyAt(0, place)] != LAST_KEY)
    {
        id = lists[idAt(0, place)];
        bodyColors[3 * params.bodyStride + id] = place;
    }
    bodyColors[4 * params.bodyStride + place] = id;
}
