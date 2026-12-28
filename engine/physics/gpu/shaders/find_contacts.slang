// Which shapes may touch, on the GPU. The boxes are fat ones, so only shapes that left theirs look
// for new contacts: among moving shapes through a grid, whose cells are half as large as the largest shapes in it
// (the few larger ones are tested one by one), and among static shapes through the CPU's static tree. Contacts
// keep their slot, manifold and color for as long as the boxes overlap.
#include "physics_types.slang"

[[vk::binding(17, 0)]] StructuredBuffer<TreeNode> staticNodes : register(t1);
[[vk::binding(17, 0)]] StructuredBuffer<Contact> seeds : register(t1);
[[vk::binding(18, 0)]] StructuredBuffer<Manifold> seedManifolds : register(t2);
[[vk::binding(13, 0)]] RWStructuredBuffer<uint> dispatchArgs : register(u13);
[[vk::binding(14, 0)]] RWStructuredBuffer<KeptContact> keptOut : register(u14);
[[vk::binding(15, 0)]] RWStructuredBuffer<Aabb> gridBoxes : register(u15);

static const uint NONE = ~0u;

void writeArgs(uint at, uint groups)
{
    dispatchArgs[4 * at] = groups;
    dispatchArgs[4 * at + 1] = 1;
    dispatchArgs[4 * at + 2] = 1;
    dispatchArgs[4 * at + 3] = 0;
}

bool overlap(Aabb a, Aabb b)
{
    return all(a.lower <= b.upper) && all(b.lower <= a.upper);
}
bool isLarge(Aabb a)
{
    return any(a.upper - a.lower > 2 * params.cellSize);
}
// (a new shape's box is new too)
bool looks(Aabb a)
{
    return params.findAll != 0 || a.moved == params.step;
}

// --- contacts ---

// Shape A is the one of the type that Box3D has first: a hull before a capsule before a sphere.
uint rankOf(uint type)
{
    return type == SHAPE_HULL ? 2 : type == SHAPE_CAPSULE ? 1 : 0;
}

Contact makeContact(uint idA, uint idB)
{
    Shape a = shapes[idA], b = shapes[idB];
    Contact c = (Contact)0;
    c.shapeA = idA;
    c.shapeB = idB;
    c.bodyA = a.body;
    c.bodyB = b.body;
    c.friction = sqrt(a.friction * b.friction);
    c.restitution = max(a.restitution, b.restitution);
    c.rollingResistance = max(a.rollingResistance, b.rollingResistance) * max(a.rollingRadius, b.rollingRadius);
    c.tangentVelocityA = a.tangentVelocity;
    c.tangentVelocityB = b.tangentVelocity;
    uint list = LIST_ROUND;
    if (a.type == SHAPE_HULL)
        list = b.type != SHAPE_HULL ? LIST_HULL_ROUND
               : ((a.flags | b.flags) & SHAPE_LARGE_FACES) != 0 ? LIST_LARGE_HULLS : LIST_HULLS;
    c.flags = CONTACT_ALIVE | (list << CONTACT_QUEUE_SHIFT);
    if ((a.flags & b.flags & SHAPE_CAN_RECYCLE) != 0)
        c.flags |= CONTACT_RECYCLE;
    if (((a.flags | b.flags) & SHAPE_HIT_EVENTS) != 0)
        c.flags |= CONTACT_HIT_EVENTS;
    return c;
}

uint hashPair(uint a, uint b)
{
    uint h = min(a, b) * 0x9E3779B1u ^ (max(a, b) * 0x85EBCA77u);
    h ^= h >> 15;
    h *= 0xC2B2AE3Du;
    return h ^ (h >> 13);
}

// (the table is the pairs' slots and 1, then their shapes: the lower one first)
void rememberPair(uint slot, uint a, uint b)
{
    uint at = hashPair(a, b) & params.pairMask;
    for (uint tries = 0; tries <= params.pairMask; ++tries)
    {
        uint was;
        InterlockedCompareExchange(pairTable[at], 0, slot + 1, was);
        if (was == 0)
        {
            uint key = params.pairMask + 1 + 2 * at;
            pairTable[key] = min(a, b);
            pairTable[key + 1] = max(a, b);
            return;
        }
        at = (at + 1) & params.pairMask;
    }
}

// (a < b)
bool isKnownPair(uint a, uint b)
{
    uint at = hashPair(a, b) & params.pairMask;
    for (uint tries = 0; tries <= params.pairMask; ++tries)
    {
        uint key = params.pairMask + 1 + 2 * at;
        uint slot = pairTable[at], low = pairTable[key], high = pairTable[key + 1];
        if (slot == 0)
            return false;
        if (low == a && high == b)
            return true;
        at = (at + 1) & params.pairMask;
    }
    return false;
}

// (free ones first, then new ones. The pool's own numbers change in settlePool.)
uint takeSlot()
{
    uint k;
    InterlockedAdd(pool[POOL_ALLOCATED], 1, k);
    uint free = pool[POOL_FREE];
    uint slot = k < free ? pool[POOL_SLOTS + free - 1 - k] : pool[POOL_HIGH] + (k - free);
    if (slot < params.contactCapacity)
        return slot;
    InterlockedAdd(counters[COUNTER_DROPPED], 1);
    return NONE;
}

// (as b3ShouldCreatePair)
bool mayCollide(Shape a, Shape b)
{
    if (a.body == b.body || ((a.flags | b.flags) & SHAPE_NO_PAIRS) != 0 || !filtersMatch(a, b))
        return false;
    uint flagsA = bodies[a.body].flags, flagsB = bodies[b.body].flags;
    bool anyDynamic = ((flagsA | flagsB) & (BODY_DYNAMIC | BODY_FROZEN | BODY_ASLEEP_DYNAMIC)) != 0;
    bool anyAwake = (flagsA & (BODY_STATIC | BODY_ASLEEP)) == 0 || (flagsB & (BODY_STATIC | BODY_ASLEEP)) == 0;
    return anyDynamic && anyAwake;
}

// Two shapes whose boxes overlap.
void addPair(uint i, uint j)
{
    uint a = min(i, j), b = max(i, j);
    if (isKnownPair(a, b) || !mayCollide(shapes[a], shapes[b]))
        return;
    if (rankOf(shapes[a].type) < rankOf(shapes[b].type))
    {
        uint other = a;
        a = b;
        b = other;
    }
    uint slot = takeSlot();
    if (slot == NONE)
        return;
    contacts[slot] = makeContact(a, b);
    contactStates[slot] = (ContactState)0;
    manifolds[slot].pointCount = 0;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void resetPool()
{
    pool[POOL_HIGH] = 0;
    pool[POOL_FREE] = 0;
    pool[POOL_ALLOCATED] = 0;
}

// The contacts of before: those whose boxes parted leave their slot, the others go in the table of pairs.
// (a: some shape is new or changed)
[shader("compute")]
[numthreads(64, 1, 1)]
void keepContacts(uint slot : SV_DispatchThreadID)
{
    if (slot >= push.count)
        return;
    uint idA = contacts[slot].shapeA, idB = contacts[slot].shapeB;
    if ((contacts[slot].flags & CONTACT_ALIVE) == 0)
        return;
    uint step = params.step;
    bool someNew = push.a != 0;
    if (!overlap(aabbs[idA], aabbs[idB]) || (someNew && (shapes[idA].born == step || shapes[idB].born == step)))
    {
        if ((contactStates[slot].flags & STATE_TOUCHING) != 0)
        {
            loosen(contacts[slot].bodyA);
            loosen(contacts[slot].bodyB);
        }
        contacts[slot].flags = 0;
        uint at;
        InterlockedAdd(pool[POOL_FREE], 1, at);
        pool[POOL_SLOTS + at] = slot;
        return;
    }
    if (someNew && (shapes[idA].changed == step || shapes[idB].changed == step))
    {
        contacts[slot] = makeContact(idA, idB);
        contactStates[slot].flags &= ~STATE_VALID;  // (its manifold is made again)
        loosen(contacts[slot].bodyA);
        loosen(contacts[slot].bodyB);
    }
    // (a pair is found again only by one that looks)
    if (looks(aabbs[idA]) || looks(aabbs[idB]))
        rememberPair(slot, idA, idB);
}

// Contacts the CPU had, with their manifolds.
[shader("compute")]
[numthreads(64, 1, 1)]
void seedContacts(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    Contact seed = seeds[i];
    uint slot = takeSlot();
    if (slot == NONE)
        return;
    contacts[slot] = makeContact(seed.shapeA, seed.shapeB);
    ContactState state = (ContactState)0;
    state.flags = seed.state;
    contactStates[slot] = state;
    if ((seed.state & STATE_TOUCHING) != 0)
        manifolds[slot] = seedManifolds[seed.manifold];
    else
        manifolds[slot].pointCount = 0;
    rememberPair(slot, seed.shapeA, seed.shapeB);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void settlePool()
{
    uint taken = pool[POOL_ALLOCATED], free = pool[POOL_FREE];
    uint reused = min(taken, free);
    pool[POOL_FREE] = free - reused;
    pool[POOL_HIGH] = min(pool[POOL_HIGH] + (taken - reused), params.contactCapacity);
    pool[POOL_ALLOCATED] = 0;
    counters[COUNTER_ADDED] = taken;
    writeArgs(ARGS_POOL, (pool[POOL_HIGH] + 63) / 64);
}

// --- moving shapes ---

int3 cellOf(Aabb a)
{
    return int3(floor((0.5 / params.cellSize) * (a.lower + a.upper)));
}
// (cells side by side along x have numbers side by side)
uint hashCell(int3 c)
{
    uint h = uint(c.y) * 19349663u ^ uint(c.z) * 83492791u;
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    return ((h ^ (h >> 15)) + uint(c.x)) & params.gridMask;
}

// (gpu_world.c's bucketOf: by quarters of an octave)
uint sizeBucket(float extent)
{
    return uint(clamp((asint(extent) >> 21) - ((127 - 32) << 2), 1, 255));
}

// The grid is where each cell's shapes start in gridBoxes: a row of cells is one stretch of it, and a thread
// reads several at once. (Following lists through memory was most of the search.) First they are counted,
[shader("compute")]
[numthreads(64, 1, 1)]
void insertShapes(uint id : SV_DispatchThreadID)
{
    if (id >= push.count)
        return;
    uint at = LIST_CELL * params.listStride + id;
    lists[at] = NONE;
    Aabb box = aabbs[id];
    if (box.lower.x > box.upper.x || (shapes[id].flags & SHAPE_NO_PAIRS) != 0 ||
        (bodies[shapes[id].body].flags & BODY_STATIC) != 0)
        return;
    uint slot;
    float3 size = box.upper - box.lower;
    InterlockedAdd(counters[COUNTER_SIZES + sizeBucket(max(size.x, max(size.y, size.z)))], 1);
    if (looks(box))
    {
        InterlockedAdd(counters[LIST_MOVED], 1, slot);
        lists[LIST_MOVED * params.listStride + slot] = id;
    }
    if (isLarge(box))
    {
        InterlockedAdd(counters[LIST_LARGE], 1, slot);
        lists[LIST_LARGE * params.listStride + slot] = id;
        return;
    }
    uint cell = hashCell(cellOf(box));
    InterlockedAdd(grid[cell], 1, slot);
    InterlockedAdd(counters[COUNTER_GRID], 1);
    lists[at] = cell;
    lists[LIST_IN_CELL * params.listStride + id] = slot;
}

// then the counts are added up, by blocks of 256 (start: where they are in the grid. count: how many. a: where
// the blocks' sums go),
static const uint BLOCK = 256;
groupshared uint blockSums[64];
[shader("compute")]
[numthreads(64, 1, 1)]
void sumCells(uint block : SV_GroupID, uint i : SV_GroupIndex)
{
    uint at = push.start + BLOCK * block + 4 * i;
    uint4 n = 0;
    if (BLOCK * block + 4 * i < push.count)
        n = uint4(grid[at], grid[at + 1], grid[at + 2], grid[at + 3]);
    blockSums[i] = n.x + n.y + n.z + n.w;
    GroupMemoryBarrierWithGroupSync();
    uint before = 0;
    for (uint k = 0; k < i; ++k)
        before += blockSums[k];
    if (i == 63)
        grid[push.a + block] = before + blockSums[i];
    if (BLOCK * block + 4 * i < push.count)
    {
        grid[at] = before;
        grid[at + 1] = before + n.x;
        grid[at + 2] = before + n.x + n.y;
        grid[at + 3] = before + n.x + n.y + n.z;
    }
}

// (start: the blocks' sums, by now what is before each in its own block of blocks. a: those of these)
uint startOf(uint cell)
{
    uint blocks = params.gridMask + 1, tops = blocks + (blocks >> 8);
    return grid[cell] + grid[blocks + (cell >> 8)] + grid[tops + (cell >> 16)];
}

// and each goes to its place.
[shader("compute")]
[numthreads(64, 1, 1)]
void placeShapes(uint id : SV_DispatchThreadID)
{
    if (id >= push.count)
        return;
    uint cell = lists[LIST_CELL * params.listStride + id];
    if (cell == NONE)
        return;
    Aabb box = aabbs[id];
    box.id = id;
    gridBoxes[startOf(cell) + lists[LIST_IN_CELL * params.listStride + id]] = box;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void writeFindArgs()
{
    writeArgs(LIST_MOVED, (counters[LIST_MOVED] + 63) / 64);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void findPairs(uint i : SV_DispatchThreadID)
{
    if (i >= counters[LIST_MOVED])
        return;
    uint id = lists[LIST_MOVED * params.listStride + i];
    Aabb box = aabbs[id];
    if (isLarge(box))
        return;
    // (the others' centers are within the box and half of the largest size around it)
    float scale = 1 / params.cellSize;
    int3 first = int3(floor(scale * box.lower - 1)), last = int3(floor(scale * box.upper + 1));
    uint all = counters[COUNTER_GRID];
    int y = first.y - 1, z = first.z;
    uint left = 0, at = 0;
    uint hits[16];
    uint hitCount = 0;
    // (one loop over the shapes of all rows: threads side by side then don't wait at each for the one with the
    // most in it. What overlaps comes after, for the same reason.)
    for (;;)
    {
        if (left == 0)
        {
            if (++y > last.y)
            {
                y = first.y;
                if (++z > last.z)
                    break;
            }
            uint from = hashCell(int3(first.x, y, z)), to = hashCell(int3(last.x + 1, y, z));
            at = startOf(from);
            left = startOf(to) - at + (to < from ? all : 0);
            continue;
        }
        uint4 slots = at + uint4(0, 1, 2, 3);
        slots -= select(slots >= all, all, 0);
        Aabb some[4] = { gridBoxes[slots.x], gridBoxes[slots.y], gridBoxes[slots.z], gridBoxes[slots.w] };
        uint count = min(left, 4);
        for (uint k = 0; k < count; ++k)
        {
            Aabb other = some[k];
            // (two that both look: the lower one finds the other. Rows may share numbers.)
            if (other.id == id || !overlap(box, other) || (other.id < id && looks(other)) || any(cellOf(other).yz != int2(y, z)))
                continue;
            if (hitCount < 16)
                hits[hitCount++] = other.id;
            else
                addPair(id, other.id);
        }
        left -= count;
        at = slots.x + count;
    }
    for (uint h = 0; h < hitCount; ++h)
        addPair(id, hits[h]);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void findLargePairs(uint id : SV_DispatchThreadID)
{
    uint count = counters[LIST_LARGE];
    if (id >= push.count || count == 0)
        return;
    Aabb box = aabbs[id];
    if (box.lower.x > box.upper.x || (shapes[id].flags & SHAPE_NO_PAIRS) != 0 ||
        (bodies[shapes[id].body].flags & BODY_STATIC) != 0)
        return;
    bool looking = looks(box), large = isLarge(box);
    for (uint k = 0; k < count; ++k)
    {
        uint other = lists[LIST_LARGE * params.listStride + k];
        if (other == id || (large && other < id))
            continue;
        Aabb otherBox = aabbs[other];
        if (overlap(box, otherBox) && (looking || looks(otherBox)))
            addPair(id, other);
    }
}

// --- static shapes ---

[shader("compute")]
[numthreads(64, 1, 1)]
void findStaticPairs(uint i : SV_DispatchThreadID)
{
    if (i >= counters[LIST_MOVED])
        return;
    uint id = lists[LIST_MOVED * params.listStride + i];
    Aabb box = aabbs[id];
    uint stack[48];
    uint depth = 0;
    // (a pair of nodes at a time, but the root is alone)
    uint pair = 0, inPair = 1;
    for (;;)
    {
        for (uint k = 0; k < inPair; ++k)
        {
            TreeNode node = staticNodes[pair + k];
            if (any(box.lower > node.upper) || any(node.lower > box.upper))
                continue;
            if ((node.flagIndex & LEAF_NODE) != 0)
                addPair(id, node.shape);
            else if (depth < 48)
                stack[depth++] = node.flagIndex & NODE_INDEX;
        }
        if (depth == 0)
            break;
        pair = stack[--depth];
        inPair = 2;
    }
}

// --- back to the CPU ---

[shader("compute")]
[numthreads(64, 1, 1)]
void storeContacts(uint slot : SV_DispatchThreadID)
{
    if (slot >= push.count || (contacts[slot].flags & CONTACT_ALIVE) == 0)
        return;
    uint at;
    InterlockedAdd(counters[COUNTER_KEPT], 1, at);
    KeptContact k;
    k.shapeA = contacts[slot].shapeA;
    k.shapeB = contacts[slot].shapeB;
    k.state = contactStates[slot].flags;
    k.pad = 0;
    k.manifold = manifolds[slot];
    keptOut[at] = k;
}
