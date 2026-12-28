// The scene BVH's top level refit on the GPU (render/ray_tracing/scene_bvh.h, setPosed) while instances are
// posed there: every record from its instance's row, then the tree's boxes from the leaves up.
//   cs_records   one thread per record: world to mesh, and its box in the world
//   cs_subtrees  one thread per subtree of a few dozen nodes, last node first (children come after parents)
//   cs_nodes     the nodes above them, one dispatch per height

import scene_types;

struct RefitUniforms
{
    uint count, first;           // records, subtrees or nodes; where these begin in `lists`
    uint nodesAt, recordsAt;     // byte offsets in the BVH's buffer
};

struct RefitRecord  // (mirrors SceneBvh::GpuRecord)
{
    float3 lo;
    uint slot;  // ~0: not an instance of the table (a terrain patch): its box stays
    float3 hi;
    uint pad;
};

[[vk::binding(0, 0)]] ByteAddressBuffer scene : register(t0, space0);
[[vk::binding(1, 0)]] ByteAddressBuffer records : register(t1, space0);
[[vk::binding(2, 0)]] ByteAddressBuffer lists : register(t2, space0);
[[vk::binding(0, 1)]] RWByteAddressBuffer bvh : register(u0, space1);
[[vk::binding(1, 1)]] RWByteAddressBuffer boxes : register(u1, space1);  // 32 B each: lo, whether it jumped, hi
[[vk::binding(0, 2)]] ConstantBuffer<RefitUniforms> ru : register(b0, space2);

static const float kJump = 10.0;  // (m, from one refit to the next)

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_records(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= ru.count)
        return;
    const RefitRecord r = records.Load<RefitRecord>(id.x * 32);
    if (r.slot == 0xffffffffu)
        return;
    const uint row = sceneSection(scene, kSecInstances) + r.slot * kInstanceStride;
    const float4 r0 = asfloat(scene.Load4(row)), r1 = asfloat(scene.Load4(row + 16)), r2 = asfloat(scene.Load4(row + 32));
    const float3 at = float3(r0.w, r1.w, r2.w);
    // The box round its eight corners.
    const float3 middle = 0.5 * (r.lo + r.hi), size = 0.5 * (r.hi - r.lo);
    const float3 c = float3(dot(r0.xyz, middle), dot(r1.xyz, middle), dot(r2.xyz, middle)) + at;
    const float3 e = float3(dot(abs(r0.xyz), size), dot(abs(r1.xyz), size), dot(abs(r2.xyz), size)) * 1.00001 + 1e-6 * abs(c);
    // One that jumped (a spawned body used again elsewhere) would stretch its part of the tree over all that is between,
    // and every ray would go through it: until the tree is built again it is a point where it was, which none meets.
    // (Of each 32 bytes the fourth word says that it did; a build clears it.)
    const uint3 boxAt = uint3(id.x * 32, id.x * 32 + 12, id.x * 32 + 16);
    const float3 wasLo = asfloat(boxes.Load3(boxAt.x)), wasHi = asfloat(boxes.Load3(boxAt.z));
    if (boxes.Load(boxAt.y) != 0)
        return;
    if (length(c - 0.5 * (wasLo + wasHi)) > kJump)
    {
        boxes.Store4(boxAt.x, uint4(asuint(wasLo), 1));
        boxes.Store3(boxAt.z, asuint(wasLo));
        return;
    }
    boxes.Store3(boxAt.x, asuint(c - e));
    boxes.Store3(boxAt.z, asuint(c + e));
    // World to mesh.
    const float3 a = cross(r1.xyz, r2.xyz), b = cross(r2.xyz, r0.xyz), d = cross(r0.xyz, r1.xyz);
    const float det = dot(r0.xyz, a);
    if (abs(det) <= 1e-18)
        return;
    const float s = 1.0 / det;
    const float3 i0 = s * float3(a.x, b.x, d.x), i1 = s * float3(a.y, b.y, d.y), i2 = s * float3(a.z, b.z, d.z);
    const uint o = ru.recordsAt + id.x * 64;
    bvh.Store4(o, asuint(float4(i0, -dot(i0, at))));
    bvh.Store4(o + 16, asuint(float4(i1, -dot(i1, at))));
    bvh.Store4(o + 32, asuint(float4(i2, -dot(i2, at))));
}

// A child's box, from its record or its own two children. (false: it has none, and keeps the one far away)
bool childBox(uint child, out float3 lo, out float3 hi)
{
    lo = 0.0;
    hi = 0.0;
    if (child & 0x80000000u)
    {
        if ((child & 7) == 0)
            return false;
        const uint at = ((child & 0x7fffffffu) >> 3) * 32;
        lo = asfloat(boxes.Load3(at));
        hi = asfloat(boxes.Load3(at + 16));
        return true;
    }
    const uint at = ru.nodesAt + child * 64;
    const float4 a = asfloat(bvh.Load4(at)), b = asfloat(bvh.Load4(at + 16)), c = asfloat(bvh.Load4(at + 32));
    lo = a.xyz;
    hi = float3(a.w, b.xy);
    const float3 rightLo = float3(b.zw, c.x), rightHi = c.yzw;
    if (lo.x >= 1e29)
    {
        lo = rightLo;
        hi = rightHi;
    }
    else if (rightLo.x < 1e29)
    {
        lo = min(lo, rightLo);
        hi = max(hi, rightHi);
    }
    return true;
}

void refitNode(uint node)
{
    const uint at = ru.nodesAt + node * 64;
    const uint2 children = bvh.Load2(at + 48);
    float3 lo, hi;
    if (childBox(children.x, lo, hi))
    {
        bvh.Store3(at, asuint(lo));
        bvh.Store3(at + 12, asuint(hi));
    }
    if (childBox(children.y, lo, hi))
    {
        bvh.Store3(at + 24, asuint(lo));
        bvh.Store3(at + 36, asuint(hi));
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_subtrees(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= ru.count)
        return;
    const uint begin = lists.Load((ru.first + 2 * id.x) * 4), end = lists.Load((ru.first + 2 * id.x + 1) * 4);
    for (uint n = end; n > begin; --n)
        refitNode(n - 1);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void cs_nodes(uint3 id : SV_DispatchThreadID)
{
    if (id.x < ru.count)
        refitNode(lists.Load((ru.first + id.x) * 4));
}
