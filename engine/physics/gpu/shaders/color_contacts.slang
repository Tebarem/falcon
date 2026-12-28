// Graph coloring of the touching contacts on the GPU: no two of a color share a moving body, so that a color
// is solved all at once. Contacts keep their color from step to step. New ones propose a free color of their
// two bodies, and the one with the highest number gets it; the others try again in the next round. What is
// left after the last round is the overflow color's. The CPU's contacts come with their colors: they go first.
// Contacts within a region and those between regions are never solved at the same time: each kind has its own
// colors, fewer than both together would need.
#include "physics_types.slang"

[[vk::binding(19, 0)]] StructuredBuffer<CpuContact> cpuContacts : register(t3);
[[vk::binding(13, 0)]] RWStructuredBuffer<uint> dispatchArgs : register(u13);
[[vk::binding(14, 0)]] RWStructuredBuffer<uint> wakes : register(u14);

void writeArgs(uint at, uint groups)
{
    dispatchArgs[4 * at] = groups;
    dispatchArgs[4 * at + 1] = 1;
    dispatchArgs[4 * at + 2] = 1;
    dispatchArgs[4 * at + 3] = 0;
}

bool isDynamic(uint body)
{
    return (masses[body].flags & BODY_DYNAMIC) != 0;
}

// (bodyColors is each body's colors as a mask: between regions, those of the CPU's contacts alone, within its region)
uint maskAt(uint body, bool within)
{
    return within ? 2 * params.bodyStride + body : body;
}
uint limitOf(bool within)
{
    return within ? params.regionColorLimit : params.colorLimit;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void markCpuColors(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    CpuContact c = cpuContacts[i];
    if (c.color >= OVERFLOW_COLOR)
        return;
    uint bit = 1u << c.color;
    InterlockedOr(bodyColors[c.bodyA], bit);
    InterlockedOr(bodyColors[c.bodyB], bit);
    InterlockedOr(bodyColors[params.bodyStride + c.bodyA], bit);
    InterlockedOr(bodyColors[params.bodyStride + c.bodyB], bit);
}

void useColor(uint id, bool dynamicA, bool dynamicB, bool within, uint color)
{
    if (dynamicA)
        InterlockedOr(bodyColors[maskAt(contacts[id].bodyA, within)], 1u << color);
    if (dynamicB)
        InterlockedOr(bodyColors[maskAt(contacts[id].bodyB, within)], 1u << color);
    InterlockedAdd(counters[COUNTER_COLOR_SIZE + color], 1);
}

void wake(uint body, uint by)
{
    uint slot;
    if ((bodies[body].flags & BODY_ASLEEP_DYNAMIC) != 0 && (bodies[by].flags & (BODY_STATIC | BODY_ASLEEP)) == 0 &&
        (isDynamic(by) || any(states[by].v != 0) || any(states[by].w != 0)))
    {
        InterlockedAdd(counters[COUNTER_WAKES], 1, slot);
        if (slot < MOST_WAKES)
            wakes[slot] = body;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void keepColors(uint i : SV_DispatchThreadID)
{
    if (i >= counters[COUNTER_TOUCHING])
        return;
    uint id = lists[LIST_TOUCHING * params.listStride + i];
    uint flags = contactStates[id].flags;
    uint bodyA = contacts[id].bodyA, bodyB = contacts[id].bodyB;
    wake(bodyA, bodyB);
    wake(bodyB, bodyA);

    bool dynamicA = isDynamic(bodyA), dynamicB = isDynamic(bodyB);
    uint color = (flags & STATE_COLOR) >> STATE_COLOR_SHIFT;
    if (dynamicA || dynamicB)
    {
        bool within = regionBetween(bodyA, bodyB) != NO_REGION;
        if (within != ((flags & STATE_WITHIN) != 0))
            color = 0;  // (a color of the other kind)
        uint taken = 0;
        if (params.cpuContactCount > 0 && !within)
            taken = (dynamicA ? bodyColors[params.bodyStride + bodyA] : 0) |
                    (dynamicB ? bodyColors[params.bodyStride + bodyB] : 0);
        if (color != 0 && color <= limitOf(within) && ((taken >> (color - 1)) & 1) == 0)
        {
            useColor(id, dynamicA, dynamicB, within, color - 1);
            return;
        }
        uint slot;
        InterlockedAdd(counters[LIST_UNCOLORED], 1, slot);
        lists[LIST_UNCOLORED * params.listStride + slot] = id;
        flags = (flags & ~STATE_WITHIN) | (within ? STATE_WITHIN : 0);
    }
    contactStates[id].flags = flags & ~STATE_COLOR;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void writeTouchingArgs()
{
    writeArgs(ARGS_TOUCHING, (counters[COUNTER_TOUCHING] + 63) / 64);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void writeColorArgs()
{
    writeArgs(LIST_UNCOLORED, (counters[LIST_UNCOLORED] + 63) / 64);
}

// (each contact's is another, and those of a later round are higher)
uint priorityOf(uint id, uint round)
{
    return ((round + 1) << 27) | ((id * 0x2545F491u + round * 0x61C88647u) & 0x7FFFFFFu);
}

uint nthBit(uint mask, uint n)
{
    for (uint i = 0; i < n; ++i)
        mask &= mask - 1;
    return firstbitlow(mask);
}

// (start is the round)
[shader("compute")]
[numthreads(64, 1, 1)]
void proposeColors(uint i : SV_DispatchThreadID)
{
    if (i >= counters[LIST_UNCOLORED])
        return;
    uint id = lists[LIST_UNCOLORED * params.listStride + i];
    uint at = LIST_PROPOSED * params.listStride + i;
    lists[at] = OVERFLOW_COLOR;
    if ((contactStates[id].flags & STATE_COLOR) != 0)
        return;
    uint bodyA = contacts[id].bodyA, bodyB = contacts[id].bodyB;
    bool dynamicA = isDynamic(bodyA), dynamicB = isDynamic(bodyB);
    bool within = (contactStates[id].flags & STATE_WITHIN) != 0;
    uint used = (dynamicA ? bodyColors[maskAt(bodyA, within)] : 0) | (dynamicB ? bodyColors[maskAt(bodyB, within)] : 0);
    uint free = ~used & ((1u << limitOf(within)) - 1);
    if (free == 0)
        return;
    // The lowest free one, or after a lost round one of the next: a body's contacts spread out.
    uint priority = priorityOf(id, push.start);
    uint color = nthBit(free, (priority >> 7) % min(countbits(free), 2 * push.start + 1));
    lists[at] = color;
    if (dynamicA)
        InterlockedMax(claims[COLOR_COUNT * bodyA + color], priority);
    if (dynamicB)
        InterlockedMax(claims[COLOR_COUNT * bodyB + color], priority);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void claimColors(uint i : SV_DispatchThreadID)
{
    if (i >= counters[LIST_UNCOLORED])
        return;
    uint color = lists[LIST_PROPOSED * params.listStride + i];
    if (color == OVERFLOW_COLOR)
        return;
    uint id = lists[LIST_UNCOLORED * params.listStride + i];
    uint bodyA = contacts[id].bodyA, bodyB = contacts[id].bodyB;
    bool dynamicA = isDynamic(bodyA), dynamicB = isDynamic(bodyB);
    uint priority = priorityOf(id, push.start);
    if ((dynamicA && claims[COLOR_COUNT * bodyA + color] != priority) ||
        (dynamicB && claims[COLOR_COUNT * bodyB + color] != priority))
        return;
    contactStates[id].flags |= (color + 1) << STATE_COLOR_SHIFT;
    useColor(id, dynamicA, dynamicB, (contactStates[id].flags & STATE_WITHIN) != 0, color);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void overflowColors(uint i : SV_DispatchThreadID)
{
    if (i >= counters[LIST_UNCOLORED])
        return;
    uint id = lists[LIST_UNCOLORED * params.listStride + i];
    if ((contactStates[id].flags & STATE_COLOR) != 0)
        return;
    contactStates[id].flags |= (OVERFLOW_COLOR + 1) << STATE_COLOR_SHIFT;
    InterlockedAdd(counters[COUNTER_COLOR_SIZE + OVERFLOW_COLOR], 1);
}

// Then they get their places: those within regions first, region by region and by color, then the others by color.
[shader("compute")]
[numthreads(64, 1, 1)]
void countStretches(uint i : SV_DispatchThreadID)
{
    if (i >= counters[COUNTER_TOUCHING])
        return;
    uint id = lists[LIST_TOUCHING * params.listStride + i];
    uint color = (contactStates[id].flags & STATE_COLOR) >> STATE_COLOR_SHIFT;
    if (color == 0)
        return;
    color -= 1;
    uint stretch, place, bodyA = contacts[id].bodyA, bodyB = contacts[id].bodyB;
    if (color != OVERFLOW_COLOR && (contactStates[id].flags & STATE_WITHIN) != 0)
    {
        stretch = stretchWithin(regionBetween(bodyA, bodyB), color);
    }
    else
    {
        uint near = placeOf(isDynamic(bodyA) ? bodyA : bodyB);
        stretch = stretchBetween(color, near != NO_REGION ? near / REGION_SIZE : 0);
        InterlockedAdd(counters[COUNTER_BETWEEN_SIZE + color], 1);
    }
    InterlockedAdd(grid[stretch], 1, place);
    lists[LIST_STRETCH * params.listStride + id] = stretch;
    lists[LIST_IN_STRETCH * params.listStride + id] = place;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void writeColorRanges()
{
    uint between = 0, total = 0;
    for (uint c = 0; c < COLOR_COUNT; ++c)
    {
        uint size = counters[COUNTER_BETWEEN_SIZE + c];
        counters[COUNTER_COLOR_START + c] = stretchStart(stretchBetween(c, 0));
        between += size;
        total += counters[COUNTER_COLOR_SIZE + c];
        writeArgs(ARGS_COLORS + c, c != OVERFLOW_COLOR ? (size + 63) / 64 : size + params.cpuOverflowCount > 0 ? 1 : 0);
    }
    counters[COUNTER_BETWEEN] = between;
    counters[COUNTER_SOLVED] = total;
    writeArgs(ARGS_SOLVED, (total + 63) / 64);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void sortByColor(uint i : SV_DispatchThreadID)
{
    if (i >= counters[COUNTER_TOUCHING])
        return;
    uint id = lists[LIST_TOUCHING * params.listStride + i];
    if ((contactStates[id].flags & STATE_COLOR) != 0)
        colorContacts[stretchStart(lists[LIST_STRETCH * params.listStride + id]) + lists[LIST_IN_STRETCH * params.listStride + id]] = id;
}
