// The rows of instances posed on the GPU (render/posed_instances.h): between their last two physics steps'
// poses, into the instance table; what was there goes to last frame's table (motion vectors).
//   cs_pose   one thread per instance; also the sphere round its mesh where it was and is, for the shadow
//             pages under it (vsm_pages.slang cs_invalidate: negative, a caster that moved before; 0: it stood
//             still, or casts no shadow: only the nearest do, kInstanceFarMover the others)
//   cs_advance  a step further: where each was going is where it comes from, and physics' own buffer says where to
//   cs_patch    those that buffer isn't enough for, each a whole new item

import scene_types;

struct PosedInstance  // (mirrors render/posed_instances.h)
{
    float3 from;
    uint slot;
    float3 to;
    uint2 fromTurn, toTurn;  // x y z w in 16 bits each
    float3 scale;
    uint casts;  // one of the nearest: it casts a shadow
    uint body;  // its pose in physics' buffer
};
struct PoseUniforms
{
    uint count;
    float alpha;
    uint dynamic;  // kInstanceDynamic, when the shadow map has a layer for moving casters
    uint pad;
};

[[vk::binding(0, 0)]] ByteAddressBuffer poses : register(t0, space0);
[[vk::binding(0, 1)]] RWByteAddressBuffer sceneRW : register(u0, space1);
[[vk::binding(1, 1)]] RWByteAddressBuffer previous : register(u1, space1);
[[vk::binding(2, 1)]] RWByteAddressBuffer spheres : register(u2, space1);
[[vk::binding(0, 2)]] ConstantBuffer<PoseUniforms> pu : register(b0, space2);

[[vk::binding(0, 1)]] RWByteAddressBuffer posesRW : register(u0, space1);
uint snorm16(float f)
{
    const float v = clamp(f, -1.0, 1.0) * 32767.0;
    return uint(int(v + (v < 0.0 ? -0.5 : 0.5))) & 0xffff;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_advance(uint3 id : SV_DispatchThreadID)
{
    const uint at = id.x * 64;
    if (id.x >= pu.count || posesRW.Load(at + 12) == 0xffffffffu)
        return;
    const uint result = posesRW.Load(at + 60) * 64;  // (b3GpuPose: turn, place, ...)
    const float4 q = asfloat(poses.Load4(result));
    posesRW.Store3(at, posesRW.Load3(at + 16));
    posesRW.Store3(at + 16, poses.Load3(result + 16));
    posesRW.Store2(at + 28, posesRW.Load2(at + 36));
    posesRW.Store2(at + 36, uint2(snorm16(q.x) | snorm16(q.y) << 16, snorm16(q.z) | snorm16(q.w) << 16));
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_patch(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= pu.count)
        return;
    const uint from = id.x * 68;
    const uint at = poses.Load(from) * 64;
    for (uint i = 0; i < 64; i += 16)
        posesRW.Store4(at + i, poses.Load4(from + 4 + i));
}

float4 turn(uint2 q)
{
    const int4 v = int4(int(q.x << 16) >> 16, int(q.x) >> 16, int(q.y << 16) >> 16, int(q.y) >> 16);
    return max(float4(v) / 32767.0, -1.0);
}

float3 center(float4 r0, float4 r1, float4 r2, float3 c)
{
    return float3(dot(r0.xyz, c) + r0.w, dot(r1.xyz, c) + r1.w, dot(r2.xyz, c) + r2.w);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_pose(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= pu.count)
        return;
    const PosedInstance p = poses.Load<PosedInstance>(id.x * 64);
    if (p.slot == 0xffffffffu)
    {
        spheres.Store4(id.x * 16, uint4(0));
        return;
    }
    const float3 at = lerp(p.from, p.to, pu.alpha);
    const float4 q0 = turn(p.fromTurn);
    float4 q1 = turn(p.toTurn);
    if (dot(q0, q1) < 0.0)
        q1 = -q1;
    const float4 q = normalize(lerp(q0, q1, pu.alpha));
    const float3 scale = p.scale;
    const float3 x = q.xyz + q.xyz;
    const float xx = q.x * x.x, yy = q.y * x.y, zz = q.z * x.z;
    const float xy = q.x * x.y, xz = q.x * x.z, yz = q.y * x.z;
    const float wx = q.w * x.x, wy = q.w * x.y, wz = q.w * x.z;
    const float4 r0 = float4(float3(1.0 - (yy + zz), xy - wz, xz + wy) * scale, at.x);
    const float4 r1 = float4(float3(xy + wz, 1.0 - (xx + zz), yz - wx) * scale, at.y);
    const float4 r2 = float4(float3(xz - wy, yz + wx, 1.0 - (xx + yy)) * scale, at.z);

    const uint row = sceneRW.Load(kSecInstances * 4) + p.slot * kInstanceStride;
    const float4 b0 = asfloat(sceneRW.Load4(row)), b1 = asfloat(sceneRW.Load4(row + 16)), b2 = asfloat(sceneRW.Load4(row + 32));
    const uint4 tail = sceneRW.Load4(row + 48);
    const uint prev = p.slot * kInstanceStride;
    previous.Store4(prev, asuint(b0));
    previous.Store4(prev + 16, asuint(b1));
    previous.Store4(prev + 32, asuint(b2));
    previous.Store4(prev + 48, tail);
    sceneRW.Store4(row, asuint(r0));
    sceneRW.Store4(row + 16, asuint(r1));
    sceneRW.Store4(row + 32, asuint(r2));
    const uint flags = ((tail.y | pu.dynamic) & ~kInstanceFarMover) | (p.casts != 0 ? 0u : kInstanceFarMover);
    if (flags != tail.y)
        sceneRW.Store(row + 52, flags);

    const uint mesh = sceneRW.Load(kSecMeshes * 4) + tail.x * kMeshStride;
    const float3 halfSize = asfloat(sceneRW.Load3(mesh + 16)) * (65535.0 * 0.5);
    const float3 middle = asfloat(sceneRW.Load3(mesh)) + halfSize;
    const float radius = length(halfSize) * max(scale.x, max(scale.y, scale.z));
    const float3 c0 = center(b0, b1, b2, middle), c1 = center(r0, r1, r2, middle);
    const float moved = length(c1 - c0);
    const float reach = radius + 0.5 * moved;
    // Its shadow is drawn again when it moved, and when it starts or stops casting one. (Its first time
    // here, whatever it casts now: it was in its pages' static layer.)
    const bool still = flags == tail.y && all(b0 == r0) && all(b1 == r1) && all(b2 == r2);
    const bool none = (flags & tail.y & kInstanceFarMover) != 0;
    spheres.Store4(id.x * 16, asuint(float4(0.5 * (c0 + c1), still || none ? 0.0 : (tail.y & kInstanceDynamic) != 0 ? -reach : reach)));
}
