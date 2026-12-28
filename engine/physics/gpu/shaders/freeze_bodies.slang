// Bodies that stay where they are among others that do are frozen (they may tremble: a heap always does): for the
// solver they are as good as static, and what is between two of them is left as it is until one moves. Sleeping can't
// do that: Box3D puts whole islands to sleep, and in a heap of thousands some body always moves. It is decided anew
// in each step, before anything collides: what moves thaws what it touches, and something fast whatever its box
// overlaps and a layer more, so that it doesn't run into a wall. (What loses something under it: keepContacts.)
#include "physics_types.slang"

// (m/s)
static const float MOVING = 0.25, FAST = 1;

uint unrestAt(uint body)
{
    return LIST_UNREST * params.listStride + body;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void noteSpeeds(uint id : SV_DispatchThreadID)
{
    if (id >= push.count)
        return;
    uint how = 0;
    uint flags = bodies[id].flags;
    if ((flags & BODY_AWAKE) != 0)
    {
        // (a lift may be slow, and what creeps counts now and then: whenever it has left the place it was still at)
        float speed = length(states[id].v) + length(states[id].w) * length(bodies[id].maxExtent);
        bool driven = (flags & (BODY_DYNAMIC | BODY_FROZEN)) == 0;
        bool moves = speed > (driven ? 0 : MOVING) || (!driven && bodyProps[id].stillTime == 0);
        how = speed > FAST ? IS_MOVING | IS_FAST : moves ? IS_MOVING : 0;
    }
    lists[unrestAt(id)] = how;
}

void disturb(uint body, uint has, uint by, bool touching)
{
    uint near = (by & IS_FAST) != 0 ? NEAR_FAST : touching && (by & IS_MOVING) != 0 ? NEAR_MOVING : 0;
    if ((has & near) != near)
        InterlockedOr(lists[unrestAt(body)], near);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void spreadUnrest(uint slot : SV_DispatchThreadID)
{
    if (slot >= pool[POOL_HIGH] || (contacts[slot].flags & CONTACT_ALIVE) == 0)
        return;
    uint a = contacts[slot].bodyA, b = contacts[slot].bodyB;
    uint ofA = lists[unrestAt(a)], ofB = lists[unrestAt(b)];
    if (((ofA | ofB) & IS_MOVING) == 0)
        return;
    bool touching = (contactStates[slot].flags & STATE_TOUCHING) != 0;
    disturb(a, ofA, ofB, touching);
    disturb(b, ofB, ofA, touching);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void spreadFurther(uint slot : SV_DispatchThreadID)
{
    if (slot >= pool[POOL_HIGH] || (contacts[slot].flags & CONTACT_ALIVE) == 0)
        return;
    uint a = unrestAt(contacts[slot].bodyA), b = unrestAt(contacts[slot].bodyB);
    uint ofA = lists[a], ofB = lists[b];
    if ((ofA & NEAR_FAST) != 0 && (ofB & (NEAR_MOVING | NEAR_FAST)) == 0)
        InterlockedOr(lists[b], NEAR_MOVING);
    if ((ofB & NEAR_FAST) != 0 && (ofA & (NEAR_MOVING | NEAR_FAST)) == 0)
        InterlockedOr(lists[a], NEAR_MOVING);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void freezeBodies(uint id : SV_DispatchThreadID)
{
    if (id >= push.count)
        return;
    uint flags = bodies[id].flags;
    uint unrest = lists[unrestAt(id)];
    lists[unrestAt(id)] = (flags & (BODY_STATIC | BODY_ASLEEP)) != 0 ? IS_STILL : 0;
    if ((flags & BODY_AWAKE) == 0 || (flags & (BODY_DYNAMIC | BODY_FROZEN)) == 0)
        return;
    BodyProps props = bodyProps[id];
    bool frozen = (params.rules & RULE_FREEZE) != 0 && props.stillTime >= TIME_TO_FREEZE && props.sleepSpeed >= 0 &&
                  (unrest & (NEAR_MOVING | NEAR_FAST)) == 0 && (flags & BODY_ON_CPU) == 0 && all(props.force == 0) &&
                  all(props.torque == 0);
    if (frozen)
    {
        InterlockedAdd(counters[COUNTER_FROZEN], 1);
        lists[unrestAt(id)] = IS_STILL | IS_FROZEN;
    }
    if (frozen == ((flags & BODY_FROZEN) != 0))
        return;
    uint change = BODY_DYNAMIC | BODY_FROZEN;  // (one or the other)
    bodies[id].flags = flags ^ change;
    masses[id].flags ^= change;
    if (frozen)
    {
        states[id].v = 0;
        states[id].w = 0;
    }
    else
    {
        lists[unrestAt(id)] = THAWED;
        bodyProps[id].stillTime = min(props.stillTime, LOOSE_TIME);
    }
}
