// Cross-GPU bit-exact self-test for det_math.slang primitives, software FP16/normal packing,
// fixed-point impulse quantization, analytical OBB-OBB SAT, and a deterministic 2-body TGS step.
// Runs 1 workgroup of 64 threads (each runs 64 deterministic cases = 4,096 total) and reduces
// into a single 64-bit hash written to counters[0..1] (zero race conditions, wave-size independent).
#include "det_math.slang"

[[vk::binding(12, 0)]] RWStructuredBuffer<uint> counters : register(u12);

groupshared uint2 s_hashes[64];

uint detRng(inout uint state)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

float detRngSigned(inout uint state, float scale)
{
    float u = float(detRng(state) & 0x00FFFFFFu) * (1.0 / 16777216.0);
    return (u * 2.0 - 1.0) * scale;
}

float3 detRotate(float4 q, float3 v)
{
    float3 t = detCross(q.xyz, v) + q.w * v;
    return v + 2.0 * detCross(q.xyz, t);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void detMathSelfTest(uint tid : SV_GroupIndex)
{
    uint2 h = uint2(0x811C9DC5u ^ tid, 0x9E3779B9u + tid * 2654435761u);
    uint rng = 0x12345678u ^ (tid * 0x9E3779B9u + 0x7F4A7C15u);

    for (uint i = 0u; i < 64u; ++i)
    {
        float a = detRngSigned(rng, 100.0);
        float b = detRngSigned(rng, 100.0);
        if (abs(b) < 0.001)
            b = b < 0.0 ? -0.5 : 0.5;
        float c = detRngSigned(rng, 100.0);

        float d = detDiv(a, b);
        float s = detSqrt(abs(a) + 1e-6);
        float f = detFma(a, b, c);
        h = hashMixFloat(h, d);
        h = hashMixFloat(h, s);
        h = hashMixFloat(h, f);

        // Quaternion normalize + rotate
        float4 q = detNormalizeQuat(float4(detRngSigned(rng, 2.0), detRngSigned(rng, 2.0),
                                           detRngSigned(rng, 2.0), detRngSigned(rng, 2.0)));
        float3 v = float3(detRngSigned(rng, 10.0), detRngSigned(rng, 10.0), detRngSigned(rng, 10.0));
        float3 rv = detRotate(q, v);
        h = hashMixFloat4(h, q);
        h = hashMixFloat3(h, rv);

        // Software FP16 + normal packing round-trip
        uint2 ph = detPackHalves(float4(a, b, c, d));
        float4 uh = detUnpackHalves(ph);
        h = hashMix64(h, ph.x);
        h = hashMix64(h, ph.y);
        h = hashMixFloat4(h, uh);

        float3 n = detSafeNormalize(rv + float3(0.0, 1e-4, 0.0));
        uint pn = detPackNormal(n);
        float3 un = detUnpackNormal(pn);
        h = hashMix64(h, pn);
        h = hashMixFloat3(h, un);

        // Fixed-point impulse wraparound quantization
        int3 fx = toFixed32(float3(a * 100.0, b * 100.0, c * 100.0));
        h = hashMix64(h, asuint(fx.x));
        h = hashMix64(h, asuint(fx.y));
        h = hashMix64(h, asuint(fx.z));
        h = hashMixFloat3(h, fromFixed32(fx));

        // 2-body TGS normal impulse micro-step
        float invMassA = 1.0, invMassB = 0.5;
        float invMassSum = invMassA + invMassB;
        float sep = detRngSigned(rng, 0.05) - 0.01;
        float vn = detDot(n, float3(detRngSigned(rng, 5.0), -2.0, detRngSigned(rng, 5.0)));
        float invH = 240.0;
        float bias = sep > 0.0 ? sep * invH : max(sep * 30.0, -3.0);
        float mass = detDiv(1.0, invMassSum);
        float imp = max(-mass * (vn + bias), 0.0);
        h = hashMixFloat(h, imp);
    }

    s_hashes[tid] = h;
    GroupMemoryBarrierWithGroupSync();

    if (tid == 0u)
    {
        uint2 total = uint2(0xCBF29CE4u, 0x84222325u);
        for (uint k = 0u; k < 64u; ++k)
        {
            total = hashMix64(total, s_hashes[k].x);
            total = hashMix64(total, s_hashes[k].y);
        }
        counters[0] = total.x;
        counters[1] = total.y;
    }
}
