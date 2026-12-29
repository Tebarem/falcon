// What b3FinalizeBodiesTask (solver.c) does on the CPU: the bodies' poses after the step, how long they have
// rested, which moved so far that they may have passed through something, and the boxes of the shapes that left
// theirs. The bodies stay here from step to step: the CPU gets a copy, and takes from it what it needs. The
// fast ones are swept (sweep_bodies.slang). The CPU finishes those with a shape that only it knows, and bullets.
#include "finished_bodies.slang"

[[vk::binding(13, 0)]] RWStructuredBuffer<uint> awakeBodies : register(u13);

static const float TIME_TO_SLEEP = 0.5;

// All of its way, for a body that turns out fast. (apart from finishBodies, which writes to eight buffers as it is:
// SDL_GPU has no more)
[shader("compute")]
[numthreads(64, 1, 1)]
void startWays(uint i : SV_DispatchThreadID)
{
    if (i < push.count)
        bodyColors[awakeBodies[i]] = asuint(1.0);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void finishBodies(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint id = awakeBodies[i];
    Body body = bodies[id];
    if ((body.flags & BODY_FROZEN) != 0)
    {
        body.sleepTime += params.dt;
        bodies[id].sleepTime = body.sleepTime;
        InterlockedAdd(counters[COUNTER_RESTING], 1);
        tell(id, body, states[id]);
        return;
    }
    State s = solverStates[solverOf(id)];
    Mass mass = masses[id];
    BodyProps props = bodyProps[id];
    float4 dq = turnOf(s);

    // (the velocity of the farthest point, for the turning)
    float speed = length(s.v) + length(modifiedCross(abs(invRotate(body.q, s.w)), props.maxExtent));
    float moved = length(s.dp) + 2 * length(modifiedCross(abs(invRotate(body.q, dq.xyz)), props.maxExtent));

    uint capped = mass.flags & BODY_SPEED_CAPPED;
    uint flags = mass.flags & ~(BODY_FAST | BODY_SPEED_CAPPED | BODY_HAD_TOI);
    if ((params.rules & RULE_SLEEP) == 0 || max(speed, 0.5 * moved / params.dt) > props.sleepSpeed)
    {
        body.sleepTime = 0;
        if ((params.rules & RULE_CONTINUOUS) != 0 && max(moved, speed * params.dt) > props.fastMotion)
            flags |= BODY_FAST;
    }
    else
    {
        body.sleepTime += params.dt;
    }
    float3 still = body.center + s.dp - props.stillCenter;
    float4 stillTurn = invMulQuat(props.stillQ, mulQuat(dq, body.q));
    if (length(still) + 2 * length(modifiedCross(abs(stillTurn.xyz), props.maxExtent)) > STILL_WAY)
    {
        bodyProps[id].stillQ = normalizeQuat(mulQuat(dq, body.q));
        bodyProps[id].stillCenter = body.center + s.dp;
        bodyProps[id].stillTime = 0;
    }
    else
    {
        bodyProps[id].stillTime = props.stillTime + params.dt;
    }
    if (props.sleepSpeed >= 0)
        InterlockedAdd(counters[body.sleepTime >= TIME_TO_SLEEP ? COUNTER_RESTING : COUNTER_MOVING], 1);

    if ((flags & BODY_ON_CPU) != 0 || (flags & (BODY_FAST | BODY_BULLET)) == (BODY_FAST | BODY_BULLET))
    {
        handOver(id, s, flags | capped);
        flags |= BODY_HANDED_OVER;
    }
    else if ((flags & BODY_FAST) != 0)
    {
        uint slot;
        InterlockedAdd(counters[COUNTER_FAST_BODIES], 1, slot);
        lists[LIST_FAST_BODIES * params.listStride + slot] = id;
    }

    body.center += s.dp;
    body.q = normalizeQuat(mulQuat(dq, body.q));
    body.p = body.center - rotate(body.q, props.localCenter);
    body.flags = flags | capped;
    bodies[id] = body;

    turnInertia(mass, props, body.q);
    mass.flags = flags & ~BODY_HANDED_OVER;
    masses[id] = mass;

    s.dp = 0;
    s.dq = 0;
    packInertia(s, mass.invMass, inertiaOf(mass));
    states[id] = s;

    if (any(props.force != 0) || any(props.torque != 0))
    {
        bodyProps[id].force = 0;
        bodyProps[id].torque = 0;
    }

    tell(id, body, s);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void finishShapes(uint id : SV_DispatchThreadID)
{
    if (id >= push.count || (shapes[id].flags & SHAPE_BOUNDED) == 0)
        return;
    Shape shape = shapes[id];
    Body body = bodies[shape.body];
    if ((body.flags & BODY_AWAKE) == 0 || (body.flags & (BODY_HANDED_OVER | BODY_FROZEN)) != 0)
        return;
    if ((body.flags & BODY_FAST) == 0)
    {
        finishBox(id, shape, body);
        return;
    }
    uint slot;
    InterlockedAdd(counters[COUNTER_FAST_SHAPES], 1, slot);
    lists[LIST_FAST_SHAPES * params.listStride + slot] = id;
}
