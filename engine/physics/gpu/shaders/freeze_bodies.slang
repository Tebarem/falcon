// Active-only freezing & deterministic InterlockedOr thaw bits (replaces legacy all-body freeze scan).
// Tracks sleeping/frozen transitions via CTR_FROZEN_CHANGED so the Frozen Spatial Grid is rebuilt
// ONLY when a body actually freezes or thaws (0 ms overhead in steady state!).
#include "physics_types.slang"

[[vk::binding(17, 0)]] StructuredBuffer<Aabb> thawBoxes : register(t1);
[[vk::binding(13, 0)]] RWStructuredBuffer<uint> awakeBodies : register(u13);
[[vk::binding(14, 0)]] RWStructuredBuffer<BodyResult> resultsOut : register(u14);
[[vk::binding(15, 0)]] RWStructuredBuffer<Aabb> frozenEntries : register(u15);

// Evaluate freeze/thaw decisions only over awakeBodies[] (frozen bodies are fast-skipped).
[shader("compute")]
[numthreads(64, 1, 1)]
void freezeBodies(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint id = awakeBodies[i];
    uint flags = bodies[id].flags;
    if ((flags & BODY_AWAKE) == 0u || (flags & (BODY_STATIC | BODY_ASLEEP)) != 0u)
    {
        tileMap[bodyStillAt(id)] = (flags & (BODY_STATIC | BODY_ASLEEP)) != 0u ? IS_STILL : 0u;
        return;
    }
    if ((flags & (BODY_DYNAMIC | BODY_FROZEN)) == 0u)
    {
        bool kMoves = detDot(states[id].v, states[id].v) > 1.0e-8 || detDot(states[id].w, states[id].w) > 1.0e-8;
        tileMap[bodyStillAt(id)] = kMoves ? (IS_ACTIVE | IS_MOVING) : 0u;
        return;
    }
    bool thawAll = (params.rules & RULE_THAW_ALL) != 0u;
    bool wasFrozen = (flags & BODY_FROZEN) != 0u;
    if (wasFrozen && !thawAll && push.start > 0u)
    {
        float3 bLo = bodies[id].center - bodies[id].maxExtent;
        float3 bHi = bodies[id].center + bodies[id].maxExtent;
        for (uint t = 0u; t < push.start; ++t)
        {
            if (all(bLo <= thawBoxes[t].upper) && all(thawBoxes[t].lower <= bHi))
            {
                thawAll = true;
                break;
            }
        }
    }
    if (thawAll)
        bodyProps[id].stillTime = 0.0;
    if (!thawAll && (params.rules & RULE_FREEZE) == 0u && !wasFrozen)
    {
        tileMap[bodyStillAt(id)] = IS_ACTIVE | IS_MOVING;
        return;
    }
    uint unrest = tileMap[bodyStillAt(id)];
    BodyProps props = bodyProps[id];
    float speed = detLength(states[id].v) + detLength(states[id].w) * detLength(bodies[id].maxExtent);
    bool dynMoves = speed > 0.25 || props.stillTime == 0.0;
    bool frozen = !thawAll && (params.rules & RULE_FREEZE) != 0u && props.stillTime >= TIME_TO_FREEZE &&
                  props.sleepSpeed >= 0.0 && (unrest & (NEAR_MOVING | NEAR_FAST)) == 0u &&
                  (flags & BODY_ON_CPU) == 0u && all(props.force == 0.0) && all(props.torque == 0.0);
    float prevSleep = bodies[id].sleepTime;
    float nextSleep = prevSleep;
    if (frozen)
    {
        InterlockedAdd(counters[CTR_FROZEN], 1u);
        nextSleep = prevSleep + params.dt;
        bodies[id].sleepTime = nextSleep;
        InterlockedAdd(counters[CTR_RESTING], 1u);
        tileMap[bodyStillAt(id)] = IS_STILL | IS_FROZEN;
    }
    else
    {
        tileMap[bodyStillAt(id)] = IS_ACTIVE | (dynMoves ? IS_MOVING : 0u);
    }
    if (frozen == wasFrozen)
    {
        if (frozen && prevSleep < TIME_TO_SLEEP && nextSleep >= TIME_TO_SLEEP)
        {
            Body b = bodies[id];
            BodyResult r;
            r.q = b.q;
            r.pStep = float4(b.p, asfloat(params.step));
            r.vSleep = float4(0.0, 0.0, 0.0, nextSleep);
            r.wFlags = float4(0.0, 0.0, 0.0, asfloat((b.flags & ~(BODY_HANDED_OVER | BODY_HAD_TOI | BODY_FROZEN)) | BODY_DYNAMIC));
            resultsOut[id] = r;
        }
        return;
    }
    InterlockedAdd(counters[CTR_FROZEN_CHANGED], 1u);
    uint change = BODY_DYNAMIC | BODY_FROZEN;
    bodies[id].flags = flags ^ change;
    masses[id].flags ^= change;
    if (frozen)
    {
        states[id].v = float3(0.0, 0.0, 0.0);
        states[id].w = float3(0.0, 0.0, 0.0);
        Body b = bodies[id];
        BodyResult r;
        r.q = b.q;
        r.pStep = float4(b.p, asfloat(params.step));
        r.vSleep = float4(0.0, 0.0, 0.0, nextSleep);
        r.wFlags = float4(0.0, 0.0, 0.0, asfloat((b.flags & ~(BODY_HANDED_OVER | BODY_HAD_TOI | BODY_FROZEN)) | BODY_DYNAMIC));
        resultsOut[id] = r;
    }
    else
    {
        tileMap[bodyStillAt(id)] = THAWED | IS_ACTIVE;
        bodyProps[id].stillTime = thawAll ? 0.0 : min(props.stillTime, LOOSE_TIME);
    }
}

// Persistent Frozen Spatial Grid: rebuilt ONLY when CTR_FROZEN_CHANGED > 0 (or findAll != 0).
// Layout in frozenGrid[]: [0..N) starts, [N..2N) counts, [2N..2N+shapeStride) shapeIds (N = frozenGridMask + 1).
[shader("compute")]
[numthreads(64, 1, 1)]
void countFrozenShapes(uint id : SV_DispatchThreadID)
{
    if (id >= push.count)
        return;
    ShapeGeom g = shapes[id];
    if ((g.flags & SHAPE_NO_PAIRS) != 0u)
        return;
    if ((bodies[g.body].flags & BODY_FROZEN) == 0u)
        return;
    Aabb box = aabbs[id];
    if (box.lower.x > box.upper.x)
        return;
    float3 lower, upper;
    tightBoundsOf(g, bodies[g.body], lower, upper);
    int3 cell = cellOfPoint(0.5 * (lower + upper), params.invCellSize);
    uint bucket = hashCellMask(cell, params.frozenGridMask);
    InterlockedAdd(frozenGrid[bucket], 1u);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void placeFrozenShapes(uint id : SV_DispatchThreadID)
{
    if (id >= push.count)
        return;
    ShapeGeom g = shapes[id];
    if ((g.flags & SHAPE_NO_PAIRS) != 0u)
        return;
    if ((bodies[g.body].flags & BODY_FROZEN) == 0u)
        return;
    Aabb box = aabbs[id];
    if (box.lower.x > box.upper.x)
        return;
    uint N = params.frozenGridMask + 1u;
    float3 lower, upper;
    tightBoundsOf(g, bodies[g.body], lower, upper);
    int3 cell = cellOfPoint(0.5 * (lower + upper), params.invCellSize);
    uint bucket = hashCellMask(cell, params.frozenGridMask);
    uint cursor;
    InterlockedAdd(frozenGrid[N + bucket], 1u, cursor);
    Aabb entry;
    entry.lowerId = float4(lower, asfloat(id));
    entry.upperMoved = float4(upper, asfloat(packCellTag(cell) | (shapeRankOf(g.type) << 30u)));
    frozenEntries[frozenGrid[bucket] + cursor] = entry;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void clearFrozenGrid(uint i : SV_DispatchThreadID)
{
    if (i < push.count)
        frozenGrid[i] = 0u;
}
