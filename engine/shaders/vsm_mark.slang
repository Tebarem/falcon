// Virtual shadow map page requests: reconstruct each pixel's world position from the depth
// buffer (half resolution) and request the page of the finest clipmap level its footprint needs.

import scene_types;
import vsm;
import lighting;

struct MarkUniforms
{
    VsmParams vsm;
    float4 cameraPos;
    float4 cameraRight;    // w = 1 / P00
    float4 cameraUp;       // w = 1 / P11
    float4 cameraForward;  // w = zNear
    uint4 screen;          // width, height
};

[[vk::binding(0, 0)]] Sampler2D<float> depth : register(t0, space0) : register(s0, space0);
[[vk::binding(1, 0)]] ByteAddressBuffer lights : register(t1, space0);
[[vk::binding(0, 1)]] RWByteAddressBuffer state : register(u0, space1);
[[vk::binding(0, 2)]] ConstantBuffer<MarkUniforms> u : register(b0, space2);

groupshared uint gsReq[64];

void request(uint e)
{
    const uint addr = (u.vsm.layout.z + (e >> 5)) * 4, bit = 1u << (e & 31);
    if ((state.Load(addr) & bit) == 0)  // most neighbours want the same page: skip the atomic
        state.InterlockedOr(addr, bit);
}

// Deduplicate a page request across the 8x8 workgroup before touching the global request
// bitmask (all threads in the workgroup must call this uniformly for the barriers).
void requestDedup(uint e, uint gi)
{
    gsReq[gi] = e;
    GroupMemoryBarrierWithGroupSync();
    if (e != 0xffffffffu)
    {
        bool first = true;
        for (uint j = 0; j < gi; ++j)
        {
            if (gsReq[j] == e)
            {
                first = false;
                break;
            }
        }
        if (first)
            request(e);
    }
    GroupMemoryBarrierWithGroupSync();
}

[shader("compute")]
[numthreads(8, 8, 1)]
void cs_mark(uint3 tid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    const uint2 pixel = tid.xy * 2;
    bool active = pixel.x < u.screen.x && pixel.y < u.screen.y;
    float d = 0.0;
    if (active)
    {
        d = fetchFloat(depth, pixel, 1.0 / float2(u.screen.xy));
        if (d <= 0.0)
            active = false;  // sky
    }

    float3 p = 0.0;
    float dist = 0.0;
    uint sunReq = 0xffffffffu;
    uint sunBlend0 = 0xffffffffu, sunBlend1 = 0xffffffffu, sunBlend2 = 0xffffffffu, sunBlend3 = 0xffffffffu;
    if (active)
    {
        const float2 ndc = float2((pixel.x + 0.5) / u.screen.x * 2.0 - 1.0, 1.0 - (pixel.y + 0.5) / u.screen.y * 2.0);
        const float3 dir = normalize(u.cameraForward.xyz + u.cameraRight.xyz * (ndc.x * u.cameraRight.w) +
                                     u.cameraUp.xyz * (ndc.y * u.cameraUp.w));
        const float viewZ = u.cameraForward.w / d;  // reverse-Z, infinite far: depth = zNear / viewZ
        dist = viewZ / dot(dir, u.cameraForward.xyz);
        p = u.cameraPos.xyz + dir * dist;
        const float2 xy = lightXY(u.vsm, p);
        const float kf = levelCoord(u.vsm, dist);
        for (uint k = desiredLevel(u.vsm, dist); k < u.vsm.config.x; ++k)
        {
            const int2 page = worldPage(u.vsm, k, xy);
            if (!inWindow(u.vsm, k, page))
                continue;
            sunReq = pageEntry(k, page);
            // Where the resolve blends toward the next level, it needs that level's pages too (with
            // slack: see levelBlend).
            if (levelBlend(u.vsm, k, kf, xy, kBlendSlack) > 0.0)
            {
                const float margin = kBlendMarginTexels * levelWorldSize(u.vsm, k + 1) / float(kLevelTexels);
                const int2 n0 = worldPage(u.vsm, k + 1, xy + float2(-margin, -margin));
                const int2 n1 = worldPage(u.vsm, k + 1, xy + float2(margin, -margin));
                const int2 n2 = worldPage(u.vsm, k + 1, xy + float2(-margin, margin));
                const int2 n3 = worldPage(u.vsm, k + 1, xy + float2(margin, margin));
                if (inWindow(u.vsm, k + 1, n0))
                    sunBlend0 = pageEntry(k + 1, n0);
                if (inWindow(u.vsm, k + 1, n1))
                    sunBlend1 = pageEntry(k + 1, n1);
                if (inWindow(u.vsm, k + 1, n2))
                    sunBlend2 = pageEntry(k + 1, n2);
                if (inWindow(u.vsm, k + 1, n3))
                    sunBlend3 = pageEntry(k + 1, n3);
            }
            break;
        }
    }
    requestDedup(sunReq, gi);
    requestDedup(sunBlend0, gi);
    requestDedup(sunBlend1, gi);
    requestDedup(sunBlend2, gi);
    requestDedup(sunBlend3, gi);

    // Shadowed local lights reaching this point: the page of the face it projects into.
    for (uint s = 0; s < u.vsm.local.x; ++s)
    {
        uint localReq = 0xffffffffu;
        uint localBlend0 = 0xffffffffu, localBlend1 = 0xffffffffu, localBlend2 = 0xffffffffu, localBlend3 = 0xffffffffu;
        if (active)
        {
            const LightGpu l = loadLight(lights, slotLight(u.vsm, s));
            const float3 dl = p - l.positionRange.xyz;
            if (dot(dl, dl) < l.positionRange.w * l.positionRange.w && spotAttenuation(l, -normalize(dl)) > 0.0)
            {
                const uint f = pickFace(l, dl);
                const ShadowFace face = shadowFace(l, f);
                const float3 fp = faceProject(face, l.positionRange.xyz, p);
                if (fp.z > localNear(u.vsm, l) && all(fp.xy >= 0.0) && all(fp.xy < 1.0))
                {
                    const uint m = desiredFaceMip(u.vsm, face, fp.z, dist);
                    localReq = localEntry(u.vsm, s, f, m, uint2(fp.xy * float(facePages(m))));
                    if (faceMipBlend(m, faceMipCoord(u.vsm, face, fp.z, dist), kBlendSlack) > 0.0)
                    {
                        const float pages = float(facePages(m + 1));
                        const float margin = kBlendMarginTexels / (pages * float(kVsmPageTexels));  // in face uv
                        const uint maxP = uint(pages) - 1;
                        localBlend0 = localEntry(u.vsm, s, f, m + 1, min(uint2(saturate(fp.xy + float2(-margin, -margin)) * pages), maxP));
                        localBlend1 = localEntry(u.vsm, s, f, m + 1, min(uint2(saturate(fp.xy + float2(margin, -margin)) * pages), maxP));
                        localBlend2 = localEntry(u.vsm, s, f, m + 1, min(uint2(saturate(fp.xy + float2(-margin, margin)) * pages), maxP));
                        localBlend3 = localEntry(u.vsm, s, f, m + 1, min(uint2(saturate(fp.xy + float2(margin, margin)) * pages), maxP));
                    }
                }
            }
        }
        requestDedup(localReq, gi);
        requestDedup(localBlend0, gi);
        requestDedup(localBlend1, gi);
        requestDedup(localBlend2, gi);
        requestDedup(localBlend3, gi);
    }
}
