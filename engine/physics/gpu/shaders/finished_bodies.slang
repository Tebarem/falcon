// What finish_step.slang and sweep_bodies.slang share: how a body and a shape leave the step.
#include "physics_types.slang"

[[vk::binding(14, 0)]] RWStructuredBuffer<BodyResult> resultsOut : register(u14);
[[vk::binding(14, 0)]] RWStructuredBuffer<Aabb> boxesOut : register(u14);
[[vk::binding(15, 0)]] RWStructuredBuffer<FastBody> fastOut : register(u15);

// How much of its way a fast body gets: a fraction as a float's bits, the least that one of its shapes finds.
// (in bodyColors, by body: the colors are done with)
static const uint WAY_IS_THE_CPUS = 0;
// A body whose step the CPU finishes, from where it was before.
void handOver(uint id, State s, uint flags)
{
    uint slot;
    InterlockedAdd(counters[COUNTER_FAST], 1, slot);
    FastBody fast = (FastBody)0;
    fast.v = s.v;
    fast.w = s.w;
    fast.dp = s.dp;
    fast.flags = flags;
    fast.dq = turnOf(s);
    fast.id = id;
    fastOut[slot] = fast;
}

void tell(uint id, Body body, State s)
{
    BodyResult r;
    r.q = body.q;
    r.p = body.p;
    r.step = params.step;
    r.v = s.v;
    r.sleepTime = body.sleepTime;
    r.w = s.w;
    r.flags = body.flags & ~(BODY_HANDED_OVER | BODY_HAD_TOI | BODY_FROZEN);
    r.flags |= (body.flags & BODY_FROZEN) != 0 ? BODY_DYNAMIC : 0;
    resultsOut[id] = r;
}

void boundsOf(Shape shape, float4 q, float3 p, out float3 lower, out float3 upper)
{
    if (shape.type == SHAPE_HULL)
    {
        float3 middle = p + rotate(q, 0.5 * (shape.c1 + shape.c2));
        float3 half = 0.5 * (shape.c2 - shape.c1);
        float3 reach = abs(rotate(q, float3(half.x, 0, 0))) + abs(rotate(q, float3(0, half.y, 0))) +
                       abs(rotate(q, float3(0, 0, half.z)));
        lower = middle - reach;
        upper = middle + reach;
    }
    else
    {
        float3 a = p + rotate(q, shape.c1), b = p + rotate(q, shape.c2);
        lower = min(a, b) - shape.radius;
        upper = max(a, b) + shape.radius;
    }
}

// Its fat box, when it left it. (as b3ComputeFatShapeAABB)
void finishBox(uint id, Shape shape, Body body)
{
    float3 lower, upper;
    boundsOf(shape, body.q, body.p, lower, upper);
    lower -= speculativeDistance();
    upper += speculativeDistance();
    Aabb box = aabbs[id];
    if (all(box.lower <= lower) && all(upper <= box.upper))
        return;
    box.lower = lower - shape.margin;
    box.upper = upper + shape.margin;
    box.id = id;
    box.moved = params.step + 1;  // (it looks for contacts in the next)
    aabbs[id] = box;
    boxesOut[id] = box;
}
