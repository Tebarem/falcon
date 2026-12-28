// What changed on the CPU goes into the GPU's copy of the world.
#include "physics_types.slang"

[[vk::binding(17, 0)]] StructuredBuffer<BodyPose> posesIn : register(t1);
[[vk::binding(17, 0)]] StructuredBuffer<BodyProps> propsIn : register(t1);
[[vk::binding(17, 0)]] StructuredBuffer<Shape> shapesIn : register(t1);
[[vk::binding(17, 0)]] StructuredBuffer<Aabb> aabbsIn : register(t1);
[[vk::binding(17, 0)]] StructuredBuffer<uint> wordsIn : register(t1);

[[vk::binding(14, 0)]] RWStructuredBuffer<uint> wordsOut : register(u14);

[shader("compute")]
[numthreads(64, 1, 1)]
void uploadBodyProps(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    BodyProps p = propsIn[i];
    bodyProps[p.id] = p;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void uploadBodyPoses(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    BodyPose p = posesIn[i];
    BodyProps props = bodyProps[p.id];

    Body body;
    body.q = p.q;
    body.p = p.center - rotate(p.q, props.localCenter);
    body.flags = p.flags;
    body.center = p.center;
    body.sleepTime = p.sleepTime;
    body.maxExtent = props.maxExtent;
    body.pad1 = 0;
    // One that starts to move here (frozen until now, asleep, new) thaws in this step: its contacts get their colors
    // anew (freeze_bodies.slang).
    if ((p.flags & BODY_AWAKE) != 0 && (p.flags & BODY_DYNAMIC) != 0 && (bodies[p.id].flags & BODY_DYNAMIC) == 0)
        body.flags ^= BODY_DYNAMIC | BODY_FROZEN;
    bodies[p.id] = body;
    bodyProps[p.id].stillTime = 0;

    Mass mass;
    mass.invMass = props.invMass;
    turnInertia(mass, props, p.q);
    mass.flags = body.flags;
    masses[p.id] = mass;

    State state = (State)0;
    state.v = p.v;
    state.w = p.w;
    packInertia(state, mass.invMass, inertiaOf(mass));
    states[p.id] = state;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void uploadShapes(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    Shape s = shapesIn[i];
    shapes[s.id] = s;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void uploadAabbs(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    Aabb a = aabbsIn[i];
    aabbs[a.id] = a;
}

// (words for anywhere: the hulls, the static tree, which bodies are awake)
[shader("compute")]
[numthreads(64, 1, 1)]
void uploadWords(uint i : SV_DispatchThreadID)
{
    if (i < push.count)
        wordsOut[push.start + i] = wordsIn[i];
}

[shader("compute")]
[numthreads(64, 1, 1)]
void clearWords(uint i : SV_DispatchThreadID)
{
    for (uint k = 16 * i; k < min(16 * i + 16, push.count); ++k)
        wordsOut[k] = 0;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void clearCounters(uint i : SV_DispatchThreadID)
{
    counters[i] = 0;
}
[shader("compute")]
[numthreads(64, 1, 1)]
void storeCounters(uint i : SV_DispatchThreadID)
{
    wordsOut[i] = i == COUNTER_POOL_HIGH ? pool[POOL_HIGH] : i == COUNTER_POOL_FREE ? pool[POOL_FREE] : counters[i];
}
