// Deterministic island sleep estimation via InterlockedMin label propagation over active constraints.
#include "physics_types.slang"

[[vk::binding(13, 0)]] RWStructuredBuffer<uint> awakeBodies : register(u13);

uint restlessAt(uint id)
{
    return params.bodyStride + id;
}

uint findRoot(uint id)
{
    uint next = lists[id];
    for (uint i = 0u; i < 128u && next != id; ++i)
    {
        uint further = lists[next];
        if (further != next)
            lists[id] = further;
        id = next;
        next = further;
    }
    return id;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void startIslands(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint id = awakeBodies[i];
    lists[id] = id;
    lists[restlessAt(id)] = 0u;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void joinIslands(uint rawIdx : SV_DispatchThreadID)
{
    if (rawIdx >= counters[CTR_CONSTRAINTS])
        return;
    uint mi = rawIdx;
    if (mi >= params.constraintCapacity)
        return;
    ContactMeta meta = loadContactMeta(mi);
    if (meta.bodyA >= params.bodyStride || meta.bodyB >= params.bodyStride)
        return;
    uint moves = BODY_DYNAMIC | BODY_FROZEN;
    if ((bodies[meta.bodyA].flags & moves) == 0u || (bodies[meta.bodyB].flags & moves) == 0u)
        return;
    uint a = meta.bodyA, b = meta.bodyB;
    for (uint tries = 0u; tries < 64u; ++tries)
    {
        a = findRoot(a);
        b = findRoot(b);
        if (a == b)
            return;
        uint lo = min(a, b), hi = max(a, b), was;
        EXCHANGE_IF(lists, hi, hi, lo, was);
        if (was == hi)
            return;
        a = lo;
        b = was;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void markRestless(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint id = awakeBodies[i];
    if (bodies[id].sleepTime < TIME_TO_SLEEP || bodyProps[id].sleepSpeed < 0.0)
        lists[restlessAt(findRoot(id))] = 1u;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void countRestful(uint i : SV_DispatchThreadID)
{
    if (i < push.count && lists[restlessAt(findRoot(awakeBodies[i]))] == 0u)
        InterlockedAdd(counters[CTR_RESTFUL], 1u);
}
