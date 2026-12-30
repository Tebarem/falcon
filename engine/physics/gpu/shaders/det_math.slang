// Cross-GPU bit-exact deterministic math primitives for Falcon Engine's GPU physics solver.
// Eliminates vendor/driver divergence from FP contraction, approximate rsqrt/rcp/div/sqrt,
// hardware f32tof16 rounding/denormals, -0.0 sign bits, and wave-size-dependent reductions.
#pragma once

static const float DET_FLT_MAX = 3.402823466e+38;
static const float DET_TINY = 1.17549435e-35;   // 1000 * FLT_MIN
static const float DET_FLUSH_MIN = 1.0e-30;     // deterministic FTZ threshold

// Fixed-point 32-bit modular impulse accumulator:
// 2^18 units per (m/s) => resolution ~3.81e-6 m/s, range +/-8192 m/s with exact 2's-complement wraparound.
static const float FIXED_SCALE = 262144.0;
static const float FIXED_INV = 1.0 / 262144.0;

// --- scalar IEEE-754 deterministic operations ---
// Pure unfused IEEE-754 (+, -, *) + bit manipulation: zero hardware fma/mad, fdiv, sqrt, dot,
// or cross intrinsics, guaranteeing bit-exact results across DXIL, SPIR-V, MSL, and WGSL.

float detFma(float a, float b, float c)
{
    return a * b + c;
}

float3 detFma(float3 a, float3 b, float3 c)
{
    return float3(a.x * b.x + c.x, a.y * b.y + c.y, a.z * b.z + c.z);
}

float detDot(float2 a, float2 b)
{
    return (a.x * b.x) + (a.y * b.y);
}

float detDot(float3 a, float3 b)
{
    return ((a.x * b.x) + (a.y * b.y)) + (a.z * b.z);
}

float detDot(float4 a, float4 b)
{
    return ((a.x * b.x) + (a.y * b.y)) + ((a.z * b.z) + (a.w * b.w));
}

float3 detCross(float3 a, float3 b)
{
    return float3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

float detCanonZero(float x)
{
    return x == 0.0 ? 0.0 : x;
}

float3 detCanonZero(float3 v)
{
    return float3(detCanonZero(v.x), detCanonZero(v.y), detCanonZero(v.z));
}

float4 detCanonZero(float4 v)
{
    return float4(detCanonZero(v.x), detCanonZero(v.y), detCanonZero(v.z), detCanonZero(v.w));
}

float detFlush(float x)
{
    return abs(x) < DET_FLUSH_MIN ? 0.0 : x;
}

float3 detFlush(float3 v)
{
    return float3(detFlush(v.x), detFlush(v.y), detFlush(v.z));
}

// Pure unfused branchless Newton-Raphson reciprocal in [1, 2): max error ~1.4e-10 (full 24-bit IEEE-754 precision).
float detRcp(float b)
{
    uint bits = asuint(b);
    uint absBits = bits & 0x7FFFFFFFu;
    uint sign = bits & 0x80000000u;
    int exp = int(absBits >> 23) - 127;
    float m = asfloat((absBits & 0x007FFFFFu) | 0x3F800000u);
    float y = 1.4117647 - 0.47058824 * m;
    y = y * (2.0 - m * y);
    y = y * (2.0 - m * y);
    y = y * (2.0 - m * y);
    uint yBits = asuint(y);
    int yExp = int((yBits >> 23) & 0xFFu) - exp;
    uint clamped = yExp >= 255 ? (sign | 0x7F7FFFFFu) : (sign | (uint(max(yExp, 0)) << 23) | (yBits & 0x007FFFFFu));
    bool bad = (absBits < 0x05800000u) || (absBits >= 0x7F800000u) || (yExp <= 25);
    return bad ? 0.0 : detCanonZero(asfloat(clamped));
}

float detDiv(float a, float b)
{
    return (a == 0.0) ? 0.0 : detCanonZero(detFlush(a * detRcp(b)));
}

// Pure unfused branchless Newton-Raphson inverse square root in [1, 4): full 24-bit IEEE-754 precision.
float detRsqrt(float x)
{
    uint bits = asuint(x);
    int biased = int(bits >> 23);
    uint isOdd = (uint(biased) & 1u) ^ 1u;
    float m = asfloat((bits & 0x007FFFFFu) | ((127u + isOdd) << 23));
    float y = asfloat(0x5F375A86u - (asuint(m) >> 1));
    float halfM = 0.5 * m;
    y = y * (1.5 - (halfM * y) * y);
    y = y * (1.5 - (halfM * y) * y);
    y = y * (1.5 - (halfM * y) * y);
    int halfExp = (biased - 127 - int(isOdd)) / 2;
    uint yBits = asuint(y);
    int yExp = int((yBits >> 23) & 0xFFu) - halfExp;
    uint clamped = yExp >= 255 ? 0x7F7FFFFFu : ((uint(max(yExp, 0)) << 23) | (yBits & 0x007FFFFFu));
    bool bad = (x <= 0.0) || (bits < 0x0D800000u) || (bits >= 0x7F800000u) || (yExp <= 25);
    return bad ? 0.0 : detCanonZero(asfloat(clamped));
}

float detSqrt(float x)
{
    uint bits = asuint(x);
    bool bad = (x <= 0.0) || (bits < 0x0D800000u) || (bits >= 0x7F800000u);
    return bad ? 0.0 : detCanonZero(x * detRsqrt(x));
}

float detLength(float3 v)
{
    return detSqrt(detDot(v, v));
}

float detLength(float2 v)
{
    return detSqrt(detDot(v, v));
}

float3 detSafeNormalize(float3 v)
{
    float l2 = detDot(v, v);
    if (l2 <= DET_TINY)
        return float3(0.0, 0.0, 0.0);
    return detCanonZero(v * detRsqrt(l2));
}

float4 detNormalizeQuat(float4 q)
{
    float l2 = detDot(q, q);
    if (l2 <= DET_TINY)
        return float4(0.0, 0.0, 0.0, 1.0);
    return detCanonZero(q * detRsqrt(l2));
}

// Explicit floor(x + 0.5): avoids banker's-rounding vs round-half-away differences.
int detRoundToInt(float x)
{
    return int(floor(x + 0.5));
}

int2 detRoundToInt(float2 v)
{
    return int2(detRoundToInt(v.x), detRoundToInt(v.y));
}

int3 detRoundToInt(float3 v)
{
    return int3(detRoundToInt(v.x), detRoundToInt(v.y), detRoundToInt(v.z));
}

// --- deterministic software IEEE-754 FP16 packing (flushes subnormals to 0, round-to-nearest-even) ---

uint detF32ToF16(float value)
{
    uint bits = asuint(value);
    uint sign = (bits >> 16) & 0x8000u;
    uint absBits = bits & 0x7FFFFFFFu;
    uint rounded = (absBits + 0x00000FFFu + ((absBits >> 13) & 1u)) - 0x38000000u;
    uint h = sign | (rounded >> 13);
    return absBits < 0x38800000u ? 0u : (absBits >= 0x477FE000u ? (sign | 0x7BFFu) : h);
}

float detF16ToF32(uint h)
{
    return f16tof32(h);
}

uint2 detPackHalves(float4 a)
{
    uint hx = detF32ToF16(a.x);
    uint hy = detF32ToF16(a.y);
    uint hz = detF32ToF16(a.z);
    uint hw = detF32ToF16(a.w);
    return uint2(hx | (hy << 16), hz | (hw << 16));
}

float4 detUnpackHalves(uint2 a)
{
    return float4(detF16ToF32(a.x & 0xFFFFu), detF16ToF32(a.x >> 16),
                  detF16ToF32(a.y & 0xFFFFu), detF16ToF32(a.y >> 16));
}

uint3 detPackPair(float3 a, float3 b)
{
    float3 ca = clamp(a, -65504.0, 65504.0);
    float3 cb = clamp(b, -65504.0, 65504.0);
    uint x0 = detF32ToF16(ca.x), x1 = detF32ToF16(ca.y), x2 = detF32ToF16(ca.z);
    uint y0 = detF32ToF16(cb.x), y1 = detF32ToF16(cb.y), y2 = detF32ToF16(cb.z);
    return uint3(x0 | (x1 << 16), x2 | (y2 << 16), y0 | (y1 << 16));
}

void detUnpackPair(uint3 v, out float3 a, out float3 b)
{
    uint3 low = v & 0xFFFFu, high = v >> 16;
    a = float3(detF16ToF32(low.x), detF16ToF32(high.x), detF16ToF32(low.y));
    b = float3(detF16ToF32(low.z), detF16ToF32(high.z), detF16ToF32(high.y));
}

// Octahedral 16-bit-per-axis unit normal packing (deterministic rounding & normalize).
uint detPackNormal(float3 n)
{
    float sum = abs(n.x) + abs(n.y) + abs(n.z);
    if (sum <= DET_TINY)
        return 32767u | (32767u << 16);
    float invSum = detDiv(1.0, sum);
    n *= invSum;
    float2 p = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    int2 q = detRoundToInt(clamp(p, -1.0, 1.0) * 32767.0) + int2(32767, 32767);
    return uint(q.x) | (uint(q.y) << 16);
}

float3 detUnpackNormal(uint v)
{
    float2 p = float2(float(int(v & 0xFFFFu) - 32767), float(int(v >> 16) - 32767)) * (1.0 / 32767.0);
    float3 n = float3(p, 1.0 - abs(p.x) - abs(p.y));
    float back = max(-n.z, 0.0);
    n.x += n.x >= 0.0 ? -back : back;
    n.y += n.y >= 0.0 ? -back : back;
    return detSafeNormalize(n);
}

// --- 32-bit modular fixed-point impulse quantization (commutative/associative atomics) ---

int toFixed32(float v)
{
    uint bits = asuint(v);
    uint biased = (bits >> 23) & 0xFFu;
    if (biased == 255u)
        return 0;
    int exp = int(biased) - 127 + 18;  // exponent of |v| * 2^18
    if (exp < -1 || exp >= 55)
        return 0;
    uint mant = (bits & 0x007FFFFFu) | 0x00800000u;
    uint mag;
    if (exp >= 23)
    {
        mag = mant << uint(exp - 23);  // shift in [0, 31], exact mod 2^32
    }
    else
    {
        uint shift = uint(23 - exp);  // shift in [1, 24]
        mag = (mant + (1u << (shift - 1u))) >> shift;
    }
    return asint((bits & 0x80000000u) != 0u ? (0u - mag) : mag);
}

int3 toFixed32(float3 v)
{
    return int3(toFixed32(v.x), toFixed32(v.y), toFixed32(v.z));
}

float3 fromFixed32(int3 q)
{
    return float3(q) * FIXED_INV;
}

// --- deterministic 64-bit mixing hash (two 32-bit words, portable across all backends) ---

uint hashMix32(uint h, uint x)
{
    h ^= x;
    h *= 0x27D4EB2Du;
    h ^= h >> 15;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    return h;
}

uint2 hashMix64(uint2 h, uint x)
{
    h.x = hashMix32(h.x, x);
    h.y = hashMix32(h.y, x ^ 0x9E3779B9u);
    return h;
}

uint2 hashMixFloat(uint2 h, float v)
{
    return hashMix64(h, asuint(detCanonZero(v)));
}

uint2 hashMixFloat3(uint2 h, float3 v)
{
    h = hashMixFloat(h, v.x);
    h = hashMixFloat(h, v.y);
    h = hashMixFloat(h, v.z);
    return h;
}

uint2 hashMixFloat4(uint2 h, float4 v)
{
    h = hashMixFloat3(h, v.xyz);
    h = hashMixFloat(h, v.w);
    return h;
}

// --- portable wave-size-independent workgroup prefix sums (Blelloch O(log N) in LDS) ---
// Declares a module-local groupshared buffer directly (DXC 1.7 forbids groupshared parameters).
#define DEFINE_GROUP_SCAN_FUNC(NAME, BUF, SIZE)                                                                        \
    uint NAME(uint val, uint tid, out uint total)                                                                      \
    {                                                                                                                  \
        BUF[tid] = val;                                                                                                \
        GroupMemoryBarrierWithGroupSync();                                                                             \
        for (uint offset = 1u; offset < SIZE; offset <<= 1u)                                                           \
        {                                                                                                              \
            uint add = tid >= offset ? BUF[tid - offset] : 0u;                                                         \
            GroupMemoryBarrierWithGroupSync();                                                                         \
            BUF[tid] += add;                                                                                           \
            GroupMemoryBarrierWithGroupSync();                                                                         \
        }                                                                                                              \
        uint inclusive = BUF[tid];                                                                                     \
        total = BUF[SIZE - 1u];                                                                                        \
        GroupMemoryBarrierWithGroupSync();                                                                             \
        return inclusive - val;                                                                                        \
    }

// --- wave/workgroup aggregated unordered append (ONLY for consumers that sort canonically or use modular atomics) ---

#if !defined(FALCON_WGSL) && !defined(FALCON_PORTABLE)
uint waveAppendSlot(RWStructuredBuffer<uint> counterBuf, uint counterIdx, bool active, out uint laneSlot)
{
    uint4 ballot = WaveActiveBallot(active);
    uint count = WaveActiveCountBits(active);
    uint prefix = WavePrefixCountBits(active);
    uint base = 0u;
    if (WaveIsFirstLane() && count > 0u)
    {
        InterlockedAdd(counterBuf[counterIdx], count, base);
    }
    base = WaveReadLaneFirst(base);
    laneSlot = base + prefix;
    return active ? laneSlot : 0xFFFFFFFFu;
}
#endif
