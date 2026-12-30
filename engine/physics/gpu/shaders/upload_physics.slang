// Host-to-GPU delta uploads for the compact SoA layout (Body, State, Mass, BodyProps, ShapeGeom, ShapeMat, Aabb).
#include "physics_types.slang"

[[vk::binding(17, 0)]] StructuredBuffer<BodyPose> posesIn : register(t1);
[[vk::binding(17, 0)]] StructuredBuffer<BodyProps> propsIn : register(t1);
[[vk::binding(17, 0)]] StructuredBuffer<ShapeUpload> shapesIn : register(t1);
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
    bodies[p.id].headShape = p.headShape;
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
    body.q = detNormalizeQuat(p.q);
    body.p = p.center - rotate(body.q, props.localCenter);
    body.flags = p.flags;
    body.center = p.center;
    body.sleepTime = p.sleepTime;
    body.maxExtent = props.maxExtent;
    body.headShape = props.headShape;
    if ((bodies[p.id].flags & BODY_FROZEN) != 0u)
    {
        tileMap[bodyStillAt(p.id)] = THAWED | IS_ACTIVE;
        InterlockedAdd(counters[CTR_FROZEN_CHANGED], 1u);
    }
    bodies[p.id] = body;
    bodyProps[p.id].stillTime = 0.0;

    Mass mass;
    mass.invMass = props.invMass;
    turnInertia(mass, props, body.q);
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
    ShapeUpload u = shapesIn[i];
    shapes[u.id] = u.geom;
    shapeMats[u.id] = u.mat;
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
    for (uint k = 16u * i; k < min(16u * i + 16u, push.count); ++k)
        wordsOut[k] = 0u;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void clearCounters(uint i : SV_DispatchThreadID)
{
    if (i < push.count)
        counters[i] = 0u;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void clearWarmTable(uint i : SV_DispatchThreadID)
{
    if (i < push.count)
    {
        WarmEntry empty = (WarmEntry)0;
        warmCurr[i] = empty;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void clearWarmSlots(uint i : SV_DispatchThreadID)
{
    if (i < push.count)
    {
        uint at = wordsOut[i];
        warmCurr[at].keyLo = 0u;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void storeCounters(uint i : SV_DispatchThreadID)
{
    if (i < push.count)
        wordsOut[i] = counters[i];
}
