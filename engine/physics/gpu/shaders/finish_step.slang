// Active-only end-of-step body finalization, shape AABB update, and deterministic 64-bit world hash!
// Frozen/sleeping bodies are completely skipped (0 bandwidth in frozen steady state).
#include "finished_bodies.slang"

[[vk::binding(13, 0)]] RWStructuredBuffer<uint> awakeBodies : register(u13);

[shader("compute")]
[numthreads(64, 1, 1)]
void startWays(uint i : SV_DispatchThreadID)
{
    if (i < counters[CTR_ACTIVE])
    {
        uint id = tileMap[sortedToBodyAt(i)];
        if (id != NO_TILE)
            tileMap[wayBitsAt(id)] = asuint(1.0);
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void finishBodies(uint i : SV_DispatchThreadID)
{
    if (i >= counters[CTR_ACTIVE])
        return;
    uint id = tileMap[sortedToBodyAt(i)];
    if (id == NO_TILE)
        return;
    Body body = bodies[id];
    if ((body.flags & BODY_FROZEN) != 0u)
    {
        body.sleepTime += params.dt;
        bodies[id].sleepTime = body.sleepTime;
        InterlockedAdd(counters[CTR_RESTING], 1u);
        tell(id, body, states[id]);
        return;
    }
    State s = solverStates[i];
    Mass mass = masses[id];
    BodyProps props = bodyProps[id];
    float4 dq = turnOf(s);

    float speed = detLength(s.v) + detLength(modifiedCross(abs(invRotate(body.q, s.w)), props.maxExtent));
    float moved = detLength(s.dp) + 2.0 * detLength(modifiedCross(abs(invRotate(body.q, dq.xyz)), props.maxExtent));

    uint capped = mass.flags & BODY_SPEED_CAPPED;
    uint flags = mass.flags & ~(BODY_FAST | BODY_SPEED_CAPPED | BODY_HAD_TOI);
    if ((params.rules & RULE_SLEEP) == 0u || max(speed, 0.5 * moved * params.invDt) > props.sleepSpeed)
    {
        body.sleepTime = 0.0;
        if ((params.rules & RULE_CONTINUOUS) != 0u && max(moved, speed * params.dt) > props.fastMotion)
            flags |= BODY_FAST;
    }
    else
    {
        body.sleepTime += params.dt;
    }
    float3 still = (body.center + s.dp) - props.stillCenter;
    float4 nextQ = detNormalizeQuat(mulQuat(dq, body.q));
    float4 stillTurn = invMulQuat(props.stillQ, nextQ);
    if (detLength(still) + 2.0 * detLength(modifiedCross(abs(stillTurn.xyz), props.maxExtent)) > STILL_WAY)
    {
        bodyProps[id].stillQ = nextQ;
        bodyProps[id].stillCenter = body.center + s.dp;
        bodyProps[id].stillTime = 0.0;
    }
    else
    {
        bodyProps[id].stillTime = props.stillTime + params.dt;
    }
    if (props.sleepSpeed >= 0.0)
        InterlockedAdd(counters[body.sleepTime >= TIME_TO_SLEEP ? CTR_RESTING : CTR_MOVING], 1u);

    if ((flags & BODY_ON_CPU) != 0u || (flags & (BODY_FAST | BODY_BULLET)) == (BODY_FAST | BODY_BULLET))
    {
        handOver(id, s, flags | capped);
        flags |= BODY_HANDED_OVER;
    }
    else if ((flags & BODY_FAST) != 0u)
    {
        uint slot;
        InterlockedAdd(counters[CTR_FAST_BODIES], 1u, slot);
        lists[params.offActiveIds + slot] = id;
    }

    body.center += s.dp;
    body.q = nextQ;
    body.p = body.center - rotate(body.q, props.localCenter);
    body.flags = flags | capped;
    bodies[id] = body;

    turnInertia(mass, props, body.q);
    mass.flags = flags & ~BODY_HANDED_OVER;
    masses[id] = mass;

    s.dp = float3(0.0, 0.0, 0.0);
    s.dq = float3(0.0, 0.0, 0.0);
    packInertia(s, mass.invMass, inertiaOf(mass));
    states[id] = s;

    if (any(props.force != 0.0) || any(props.torque != 0.0))
    {
        bodyProps[id].force = float3(0.0, 0.0, 0.0);
        bodyProps[id].torque = float3(0.0, 0.0, 0.0);
    }

    tell(id, body, s);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void finishShapes(uint s : SV_DispatchThreadID)
{
    if (s >= counters[CTR_ACTIVE])
        return;
    uint bodyId = tileMap[sortedToBodyAt(s)];
    if (bodyId == NO_TILE)
        return;
    Body body = bodies[bodyId];
    if ((body.flags & BODY_AWAKE) == 0u || (body.flags & (BODY_HANDED_OVER | BODY_FROZEN)) != 0u)
        return;
    uint maxShapes = min(64u, params.shapeStride + 1u);
    for (uint id = body.headShape, guard = 0u; id != NO_SHAPE && id < params.shapeStride && guard < maxShapes; id = shapes[id].nextShape, ++guard)
    {
        ShapeGeom shape = shapes[id];
        if ((shape.flags & SHAPE_BOUNDED) == 0u)
            continue;
        if ((body.flags & BODY_FAST) == 0u)
        {
            finishBox(id, shape, shapeMats[id], body);
            continue;
        }
        uint slot;
        InterlockedAdd(counters[CTR_FAST_SHAPES], 1u, slot);
        lists[params.offSortIds + slot] = id;
    }
}

// Deterministic 64-bit world state hash in canonical ascending bodyId order.
// Reduces each group of 64 bodies to a single uint2 hash, then host or final pass mixes them.
groupshared uint2 s_hashLane[64];

[shader("compute")]
[numthreads(64, 1, 1)]
void hashWorldState(uint groupId : SV_GroupID, uint tid : SV_GroupIndex)
{
    uint id = groupId * 64u + tid;
    uint2 h = uint2(0xCBF29CE4u, 0x84222325u);
    if (id < push.count)
    {
        Body b = bodies[id];
        if ((b.flags & BODY_STATIC) == 0u)
        {
            State s = states[id];
            h = hashMix64(h, id);
            h = hashMixFloat3(h, b.p);
            h = hashMixFloat4(h, b.q);
            h = hashMixFloat3(h, s.v);
            h = hashMixFloat3(h, s.w);
        }
    }
    s_hashLane[tid] = h;
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u)
    {
        uint2 total = uint2(0xCBF29CE4u ^ groupId, 0x84222325u + groupId * 0x9E3779B9u);
        for (uint k = 0u; k < 64u; ++k)
        {
            total = hashMix64(total, s_hashLane[k].x);
            total = hashMix64(total, s_hashLane[k].y);
        }
        tileMap[params.bodyStride + groupId * 2u] = total.x;
        tileMap[params.bodyStride + groupId * 2u + 1u] = total.y;
    }
}
