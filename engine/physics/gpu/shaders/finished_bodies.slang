// Shared end-of-step helpers for finish_step.slang and sweep_bodies.slang.
// Uses det_math.slang and ShapeGeom (including analytical SHAPE_BOX).
#pragma once
#include "physics_types.slang"

[[vk::binding(14, 0)]] RWStructuredBuffer<BodyResult> resultsOut : register(u14);
[[vk::binding(15, 0)]] RWStructuredBuffer<FastBody> fastOut : register(u15);

static const uint WAY_IS_THE_CPUS = 0u;

void handOver(uint id, State s, uint flags)
{
    uint slot;
    InterlockedAdd(counters[CTR_FAST], 1u, slot);
    FastBody fast = (FastBody)0;
    fast.vPad = float4(s.v, 0.0);
    fast.wPad = float4(s.w, 0.0);
    fast.dpFlags = float4(s.dp, asfloat(flags));
    fast.dq = turnOf(s);
    fast.idPad = uint4(id, 0u, 0u, 0u);
    fastOut[slot] = fast;
}

void tell(uint id, Body body, State s)
{
    BodyResult r;
    r.q = body.q;
    r.pStep = float4(body.p, asfloat(params.step));
    r.vSleep = float4(s.v, body.sleepTime);
    uint flags = body.flags & ~(BODY_HANDED_OVER | BODY_HAD_TOI | BODY_FROZEN);
    flags |= (body.flags & BODY_FROZEN) != 0u ? BODY_DYNAMIC : 0u;
    r.wFlags = float4(s.w, asfloat(flags));
    resultsOut[id] = r;
}

void finishBox(uint id, ShapeGeom shape, ShapeMat mat, Body body)
{
    float3 lower, upper;
    boundsOf(shape, body.q, body.p, lower, upper);
    float spec = speculativeDistance();
    lower -= spec;
    upper += spec;
    Aabb box = aabbs[id];
    if (all(box.lower <= lower) && all(upper <= box.upper))
        return;
    box.lower = lower - mat.margin;
    box.upper = upper + mat.margin;
    box.id = id;
    box.moved = params.step + 1u;
    aabbs[id] = box;
}
