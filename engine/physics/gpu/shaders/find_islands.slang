// How many bodies could fall asleep: Box3D puts whole islands to sleep (what touches, directly or through others),
// so one body that moves keeps a pile awake. The CPU does the sleeping and has to take the world back for it: it
// should know before that it is worth it. Each body points at another of its island with a lower number, or at
// itself; what touches is joined at the ends of those chains.
#include "physics_types.slang"

[[vk::binding(13, 0)]] RWStructuredBuffer<uint> awakeBodies : register(u13);

static const float TIME_TO_SLEEP = 0.5;

// (the lists are free by now: the links, then which islands have a body that moves)
uint restlessAt(uint id)
{
    return 4 * params.listStride + id;
}

uint endOf(uint id)
{
    uint next = lists[id];
    for (uint i = 0; i < 100000 && next != id; ++i)
    {
        // (a shorter way for those who come after)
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
    lists[restlessAt(id)] = 0;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void joinIslands(uint i : SV_DispatchThreadID)
{
    // (not the list of those that touch: it is without those between frozen bodies)
    if (i >= pool[POOL_HIGH] || (contacts[i].flags & CONTACT_ALIVE) == 0 || (contactStates[i].flags & STATE_TOUCHING) == 0)
        return;
    Contact c = contacts[i];
    uint moves = BODY_DYNAMIC | BODY_FROZEN;
    if ((bodies[c.bodyA].flags & moves) == 0 || (bodies[c.bodyB].flags & moves) == 0)
        return;
    uint a = c.bodyA, b = c.bodyB;
    for (uint tries = 0; tries < 1000; ++tries)
    {
        a = endOf(a);
        b = endOf(b);
        if (a == b)
            return;
        uint low = min(a, b), high = max(a, b), was;
        InterlockedCompareExchange(lists[high], high, low, was);
        if (was == high)
            return;
        a = low;
        b = was;  // (another thread joined it to something first)
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void markRestless(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint id = awakeBodies[i];
    if (bodies[id].sleepTime < TIME_TO_SLEEP || bodyProps[id].sleepSpeed < 0)
        lists[restlessAt(endOf(id))] = 1;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void countRestful(uint i : SV_DispatchThreadID)
{
    if (i < push.count && lists[restlessAt(endOf(awakeBodies[i]))] == 0)
        InterlockedAdd(counters[COUNTER_RESTFUL], 1);
}
