#include "terrain/world_generator.h"

#include "core/json.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>
#include <vector>

namespace fx {

const char* const kBiomeNames[uint32_t(Biome::Count)] = {"ocean",   "beach",  "meadow",  "forest",   "desert",
                                                         "badlands", "tundra", "wetland", "mountains"};

namespace {

uint32_t hash(int32_t x, int32_t z, uint32_t seed)
{
    uint32_t h = uint32_t(x) * 0x8da6b343u ^ uint32_t(z) * 0xd8163841u ^ seed * 0xcb1ab31fu;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h;
}

// Sixteen unit gradients round the circle.
constexpr float kGrad[16][2] = {{1.0f, 0.0f},         {0.92387953f, 0.38268343f},  {0.70710678f, 0.70710678f},
                                {0.38268343f, 0.92387953f},  {0.0f, 1.0f},        {-0.38268343f, 0.92387953f},
                                {-0.70710678f, 0.70710678f}, {-0.92387953f, 0.38268343f}, {-1.0f, 0.0f},
                                {-0.92387953f, -0.38268343f}, {-0.70710678f, -0.70710678f}, {-0.38268343f, -0.92387953f},
                                {0.0f, -1.0f},        {0.38268343f, -0.92387953f}, {0.70710678f, -0.70710678f},
                                {0.92387953f, -0.38268343f}};

// Gradient noise, about -1..1.
float noise(double x, double z, uint32_t seed)
{
    const double fx = std::floor(x), fz = std::floor(z);
    const int32_t ix = int32_t(int64_t(fx)), iz = int32_t(int64_t(fz));
    const float u = float(x - fx), v = float(z - fz);
    auto g = [&](int32_t cx, int32_t cz, float dx, float dz) {
        const float* d = kGrad[hash(cx, cz, seed) & 15];
        return d[0] * dx + d[1] * dz;
    };
    const float su = u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f), sv = v * v * v * (v * (v * 6.0f - 15.0f) + 10.0f);
    const float n00 = g(ix, iz, u, v), n10 = g(ix + 1, iz, u - 1.0f, v);
    const float n01 = g(ix, iz + 1, u, v - 1.0f), n11 = g(ix + 1, iz + 1, u - 1.0f, v - 1.0f);
    const float a = n00 + (n10 - n00) * su, b = n01 + (n11 - n01) * su;
    return (a + (b - a) * sv) * 1.41421356f;
}

// Fractal noise (feature size `scale` metres), about -0.6..0.6.
float fbm(double x, double z, double scale, uint32_t octaves, uint32_t seed, float gain = 0.5f)
{
    x /= scale;
    z /= scale;
    float sum = 0.0f, amplitude = 0.5f, norm = 0.0f;
    for (uint32_t o = 0; o < octaves; ++o) {
        sum += noise(x, z, seed + o * 101u) * amplitude;
        norm += amplitude;
        const double rx = x * 1.6 - z * 1.2, rz = x * 1.2 + z * 1.6;  // (rotated: grids never line up)
        x = rx;
        z = rz;
        amplitude *= gain;
    }
    return sum / norm;
}

// Ridges (sharp crests, rounded valleys), 0..1.
float ridged(double x, double z, double scale, uint32_t octaves, uint32_t seed)
{
    x /= scale;
    z /= scale;
    float sum = 0.0f, amplitude = 0.5f, norm = 0.0f, weight = 1.0f;
    for (uint32_t o = 0; o < octaves; ++o) {
        float r = 1.0f - std::fabs(noise(x, z, seed + o * 131u));
        r *= r;
        sum += r * amplitude * weight;
        norm += amplitude;
        weight = std::clamp(r * 1.5f, 0.0f, 1.0f);
        const double rx = x * 1.6 - z * 1.2, rz = x * 1.2 + z * 1.6;
        x = rx;
        z = rz;
        amplitude *= 0.5f;
    }
    return std::clamp(sum / norm, 0.0f, 1.0f);
}

float smoothstep(float a, float b, float x)
{
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

float mix(float a, float b, float t) { return a + (b - a) * t; }

// Flat-topped cells at their own heights, steep between them: 0..1.
float mesas(double x, double z, double scale, uint32_t seed)
{
    x /= scale;
    z /= scale;
    const int32_t cx = int32_t(int64_t(std::floor(x))), cz = int32_t(int64_t(std::floor(z)));
    float d1 = 1e9f, d2 = 1e9f;
    uint32_t nearest = 0;
    for (int32_t j = -1; j <= 1; ++j)
        for (int32_t i = -1; i <= 1; ++i) {
            const uint32_t h = hash(cx + i, cz + j, seed);
            const float px = float(double(cx + i) - x) + float(h & 0xffff) / 65536.0f;
            const float pz = float(double(cz + j) - z) + float(h >> 16) / 65536.0f;
            const float d = std::sqrt(px * px + pz * pz);
            if (d < d1) {
                d2 = d1;
                d1 = d;
                nearest = h;
            } else if (d < d2) {
                d2 = d;
            }
        }
    const float top = float(hash(int32_t(nearest), 7, seed) & 0xff) / 255.0f;
    return top * smoothstep(0.0f, 0.12f, d2 - d1);
}

float terrace(float h, float step, float sharpness)
{
    const float k = std::floor(h / step), f = h / step - k;
    return (k + smoothstep(0.5f - 0.5f * (1.0f - sharpness), 0.5f + 0.5f * (1.0f - sharpness), f)) * step;
}

// The biomes temperature and moisture pick between (the others are where land and sea meet, and
// where ranges rise).
constexpr uint32_t kClimateBiomes = 6;
constexpr Biome kClimateBiome[kClimateBiomes] = {Biome::Meadow, Biome::Forest, Biome::Desert, Biome::Badlands, Biome::Tundra, Biome::Wetland};
constexpr float kClimateCenter[kClimateBiomes][2] = {{0.50f, 0.45f}, {0.42f, 0.78f}, {0.82f, 0.18f}, {0.70f, 0.42f}, {0.10f, 0.42f}, {0.72f, 0.88f}};

void biomeWeights(float t, float m, float* w)
{
    float sum = 0.0f;
    for (uint32_t b = 0; b < kClimateBiomes; ++b) {
        const float dt = t - kClimateCenter[b][0], dm = m - kClimateCenter[b][1];
        w[b] = std::exp(-(dt * dt + dm * dm) * (1.0f / (2.0f * 0.11f * 0.11f)));
        sum += w[b];
    }
    float kept = 0.0f;
    for (uint32_t b = 0; b < kClimateBiomes; ++b) {
        // (A biome with little say has none: its ground doesn't show through far from it, and
        // its noise isn't evaluated. Taken off smoothly, so nothing steps where it ends.)
        w[b] = std::max(w[b] / std::max(sum, 1e-20f) - 0.08f, 0.0f);
        kept += w[b];
    }
    if (kept <= 0.0f)
        w[0] = kept = 1.0f;
    for (uint32_t b = 0; b < kClimateBiomes; ++b)
        w[b] /= kept;
}

constexpr uint32_t kLattice = 16;  // samples between climate lattice points

}  // namespace

WorldGenerator::WorldGenerator(const WorldGenSettings& settings) : s_(settings)
{
    if (s_.flatRadius > 0.0f) {
        const float flat = s_.flatRadius;
        s_.flatRadius = 0.0f;  // (the ground there as it would be)
        float w[kClimateBiomes];
        const float h = groundAt(0.0, 0.0, climateAt(0.0, 0.0), w);
        flatHeight_ = std::round(std::max(h, s_.seaLevel + 4.0f) * 2.0f) * 0.5f;
        s_.flatRadius = flat;
    }
}

WorldGenerator::Climate WorldGenerator::climateAt(double x, double z) const
{
    const uint32_t seed = s_.seed * 7919u;
    const double k = std::clamp(double(s_.scale), 0.05, 4.0);  // (the large features' width)
    const double wx = x + 450.0 * k * fbm(x, z, 2600.0 * k, 3, seed + 11), wz = z + 450.0 * k * fbm(x, z, 2600.0 * k, 3, seed + 12);
    Climate c;
    c.continent = fbm(wx, wz, 14000.0 * k, 4, seed + 1) * 1.9f + 0.3f;
    // (Borders broken up by a little small-scale noise.)
    const float jitter = 0.07f * fbm(x, z, 700.0 * std::sqrt(k), 3, seed + 5);
    c.temperature = std::clamp(0.5f + 1.35f * fbm(wx, wz, 20000.0 * k, 2, seed + 2) + jitter, 0.0f, 1.0f);
    c.moisture = std::clamp(0.5f + 1.25f * fbm(wx, wz, 9000.0 * k, 3, seed + 3) - jitter, 0.0f, 1.0f);
    c.moisture = std::min(1.0f, c.moisture + 0.2f * (1.0f - smoothstep(0.0f, 0.35f, c.continent)));  // wetter by the sea
    c.mountains = smoothstep(0.08f, 0.36f, fbm(wx, wz, 7000.0 * k, 3, seed + 4));
    // Around the origin: land, mild, no ranges.
    const float r = float(std::sqrt(x * x + z * z));
    c.start = 1.0f - smoothstep(s_.startRadius, s_.startRadius * 2.2f, r);
    c.continent = mix(c.continent, std::max(c.continent, 0.7f), c.start);
    c.temperature = mix(c.temperature, 0.46f, c.start);  // (a meadow's: none of the badlands' or forest's)
    c.moisture = mix(c.moisture, 0.5f, c.start);
    c.mountains *= 1.0f - c.start;
    return c;
}

float WorldGenerator::groundAt(double x, double z, const Climate& c, float* w) const
{
    const uint32_t seed = s_.seed * 7919u;
    const float sea = s_.seaLevel;
    const float land = smoothstep(-0.05f, 0.12f, c.continent);
    biomeWeights(c.temperature, c.moisture, w);
    float h = 0.0f;
    if (land > 0.0f) {
        for (uint32_t b = 0; b < kClimateBiomes; ++b) {
            if (w[b] <= 0.0f)
                continue;
            float v = 0.0f;
            switch (kClimateBiome[b]) {
            case Biome::Meadow:
                v = 16.0f * fbm(x, z, 650.0, 5, seed + 20) + 2.5f * fbm(x, z, 90.0, 4, seed + 21);
                break;
            case Biome::Forest:
                v = 10.0f + 30.0f * fbm(x, z, 480.0, 5, seed + 22) + 3.5f * fbm(x, z, 75.0, 4, seed + 23);
                break;
            case Biome::Desert: {
                const double dx = x + 110.0 * fbm(x, z, 450.0, 2, seed + 24), dz = z + 110.0 * fbm(x, z, 450.0, 2, seed + 25);
                // (dunes' crests only where it is mostly desert: faint crests elsewhere are lines)
                const float dunes = smoothstep(0.35f, 0.75f, w[b]);
                v = 10.0f * fbm(x, z, 1000.0, 3, seed + 26) + dunes * (16.0f * ridged(dx, dz, 240.0, 3, seed + 27) + 0.25f * ridged(x, z, 8.0, 2, seed + 28));
                break;
            }
            case Biome::Badlands: {
                // (mesas and their steps only where it is mostly badlands: at a small weight their
                // cells' edges and steps would show as straight lines in the land around)
                const float base = 28.0f * fbm(x, z, 550.0, 4, seed + 29), cut = smoothstep(0.35f, 0.75f, w[b]);
                v = cut > 0.0f ? mix(base, terrace(base + 45.0f * mesas(x, z, 320.0, seed + 30), 9.0f, 0.8f), cut) : base;
                break;
            }
            case Biome::Tundra:
                v = 14.0f * fbm(x, z, 750.0, 5, seed + 31) + 1.5f * fbm(x, z, 50.0, 3, seed + 32);
                break;
            case Biome::Wetland:
                v = 1.6f * fbm(x, z, 260.0, 4, seed + 33) - 1.0f;
                break;
            default:
                break;
            }
            h += w[b] * v;
        }
        if (c.mountains > 0.0f) {
            const float r = ridged(x, z, 1900.0 * std::sqrt(std::clamp(double(s_.scale), 0.05, 4.0)), 6, seed + 40);
            h += c.mountains * (380.0f * r * r * (0.5f + 0.5f * c.mountains) + 30.0f * fbm(x, z, 260.0, 5, seed + 41));
        }
    }
    const float landBase = sea + 2.5f + 30.0f * smoothstep(0.1f, 0.9f, c.continent);
    const float floor = sea - 6.0f - 75.0f * smoothstep(0.0f, 0.5f, -c.continent) + 4.0f * fbm(x, z, 300.0, 3, seed + 42);
    const float ground = mix(floor, landBase + h, land);
    if (s_.flatRadius <= 0.0f)
        return ground;
    // The clearing: exactly level inside, easing out (not mix's rounding: level means equal).
    const float r = float(std::sqrt(x * x + z * z));
    if (r <= s_.flatRadius)
        return flatHeight_;
    const float f = 1.0f - smoothstep(s_.flatRadius, s_.flatRadius * 2.0f, r);
    return f > 0.0f ? mix(ground, flatHeight_, f) : ground;
}

void WorldGenerator::fill(int64_t x0, int64_t z0, uint32_t step, uint32_t w, uint32_t h, float spacing, float* heights,
                          uint32_t* materials) const
{
    // The climate lattice over the block (one sample around it for the slopes), world-aligned.
    const int64_t sx0 = x0 - step, sz0 = z0 - step;
    const int64_t sx1 = x0 + int64_t(w) * step, sz1 = z0 + int64_t(h) * step;
    auto down = [](int64_t v) { return (v >= 0 ? v : v - int64_t(kLattice) + 1) / int64_t(kLattice); };
    const int64_t lx0 = down(sx0), lz0 = down(sz0), lx1 = down(sx1) + 1, lz1 = down(sz1) + 1;
    const uint32_t lw = uint32_t(lx1 - lx0 + 1), lh = uint32_t(lz1 - lz0 + 1);
    std::vector<Climate> lattice(size_t(lw) * lh);
    for (uint32_t j = 0; j < lh; ++j)
        for (uint32_t i = 0; i < lw; ++i)
            lattice[size_t(j) * lw + i] = climateAt(double((lx0 + i) * int64_t(kLattice)) * spacing, double((lz0 + j) * int64_t(kLattice)) * spacing);
    auto climate = [&](int64_t gx, int64_t gz) {
        const int64_t cx = down(gx), cz = down(gz);
        const float u = float(gx - cx * int64_t(kLattice)) / float(kLattice), v = float(gz - cz * int64_t(kLattice)) / float(kLattice);
        const Climate& a = lattice[size_t(cz - lz0) * lw + size_t(cx - lx0)];
        const Climate& b = lattice[size_t(cz - lz0) * lw + size_t(cx - lx0 + 1)];
        const Climate& c = lattice[size_t(cz - lz0 + 1) * lw + size_t(cx - lx0)];
        const Climate& d = lattice[size_t(cz - lz0 + 1) * lw + size_t(cx - lx0 + 1)];
        auto bl = [&](float Climate::*f) { return mix(mix(a.*f, b.*f, u), mix(c.*f, d.*f, u), v); };
        return Climate{bl(&Climate::continent), bl(&Climate::temperature), bl(&Climate::moisture), bl(&Climate::mountains), bl(&Climate::start)};
    };

    // Heights one sample around the block.
    const uint32_t pw = w + 2, ph = h + 2;
    std::vector<float> ground(size_t(pw) * ph);
    std::vector<Climate> climates(size_t(w) * h);
    std::vector<float> weights(size_t(w) * h * kClimateBiomes);
    float scratch[kClimateBiomes];
    for (uint32_t j = 0; j < ph; ++j)
        for (uint32_t i = 0; i < pw; ++i) {
            const int64_t gx = sx0 + int64_t(i) * step, gz = sz0 + int64_t(j) * step;
            const Climate c = climate(gx, gz);
            const bool inside = i >= 1 && j >= 1 && i <= w && j <= h;
            float* wb = inside ? &weights[(size_t(j - 1) * w + (i - 1)) * kClimateBiomes] : scratch;
            ground[size_t(j) * pw + i] = groundAt(double(gx) * spacing, double(gz) * spacing, c, wb);
            if (inside)
                climates[size_t(j - 1) * w + (i - 1)] = c;
        }

    const uint32_t seed = s_.seed * 7919u;
    const float sea = s_.seaLevel, d = 2.0f * float(step) * spacing;
    for (uint32_t j = 0; j < h; ++j)
        for (uint32_t i = 0; i < w; ++i) {
            const size_t o = size_t(j) * w + i;
            const float H = ground[size_t(j + 1) * pw + i + 1];
            heights[o] = H;
            const float dhx = (ground[size_t(j + 1) * pw + i + 2] - ground[size_t(j + 1) * pw + i]) / d;
            const float dhz = (ground[size_t(j + 2) * pw + i + 1] - ground[size_t(j) * pw + i + 1]) / d;
            const float slope = std::atan(std::sqrt(dhx * dhx + dhz * dhz)) * 57.2957795f;
            const Climate& c = climates[o];
            const float* wb = &weights[o * kClimateBiomes];
            const double x = double(x0 + int64_t(i) * step) * spacing, z = double(z0 + int64_t(j) * step) * spacing;
            const float patch = fbm(x, z, 35.0, 3, seed + 70);

            float acc[LayerCount] = {};
            const float land = smoothstep(-0.05f, 0.12f, c.continent);
            // The climate's paint.
            for (uint32_t b = 0; b < kClimateBiomes; ++b) {
                const float k = wb[b];
                if (k <= 0.0f)
                    continue;
                switch (kClimateBiome[b]) {
                case Biome::Meadow:
                    acc[Grass] += k * (1.0f - smoothstep(0.18f, 0.3f, patch));
                    acc[Dirt] += k * smoothstep(0.18f, 0.3f, patch);
                    break;
                case Biome::Forest:
                    acc[ForestFloor] += k * (1.0f - smoothstep(0.15f, 0.28f, patch));
                    acc[Grass] += k * smoothstep(0.15f, 0.28f, patch);
                    break;
                case Biome::Desert:
                    acc[Sand] += k;
                    break;
                case Biome::Badlands: {
                    const float cliff = smoothstep(12.0f, 18.0f, slope);
                    acc[RedRock] += k * cliff;
                    acc[DryGrass] += k * (1.0f - cliff) * (1.0f - smoothstep(0.1f, 0.25f, patch));
                    acc[Dirt] += k * (1.0f - cliff) * smoothstep(0.1f, 0.25f, patch);
                    break;
                }
                case Biome::Tundra: {
                    const float snow = 1.0f - smoothstep(0.12f, 0.24f, c.temperature + 0.15f * patch);
                    acc[Snow] += k * snow;
                    acc[DryGrass] += k * (1.0f - snow);
                    break;
                }
                case Biome::Wetland:
                    acc[Mud] += k * smoothstep(-0.05f, 0.1f, patch);
                    acc[Grass] += k * (1.0f - smoothstep(-0.05f, 0.1f, patch));
                    break;
                default:
                    break;
                }
            }
            float total = 0.0f;
            for (float a : acc)
                total += a;
            auto over = [&](uint32_t layer, float amount) {  // a layer laid over what is there
                amount = std::clamp(amount, 0.0f, 1.0f);
                for (float& a : acc)
                    a *= 1.0f - amount;
                acc[layer] += amount * std::max(total, 1e-3f);
            };
            // Ranges: bare rock, snow up high (lower where it is cold).
            if (c.mountains > 0.0f) {
                over(Rock, smoothstep(40.0f, 110.0f, H - sea) * c.mountains);
                const float snowline = 180.0f + 260.0f * c.temperature;
                over(Snow, smoothstep(snowline - 20.0f, snowline + 20.0f, H + 25.0f * patch) * (1.0f - smoothstep(38.0f, 46.0f, slope)));
            }
            // Steep ground: rock (red where it is dry and hot).
            const float red = wb[2] + wb[3];
            over(red > 0.5f ? RedRock : Rock, smoothstep(30.0f, 38.0f, slope));
            // Shores: sand by the sea, its floor below.
            if (land < 1.0f || H < sea + 3.0f) {
                over(Sand, (1.0f - smoothstep(sea + 1.5f, sea + 3.5f, H + 0.8f * patch)) * (1.0f - smoothstep(20.0f, 30.0f, slope)));
                over(Seabed, 1.0f - smoothstep(sea - 4.0f, sea - 1.5f, H));
            }
            // The start's clearing: dry grass with bare patches.
            if (s_.flatRadius > 0.0f) {
                const float r = float(std::sqrt(x * x + z * z)) + 8.0f * patch;
                over(patch > 0.2f ? Dirt : DryGrass, 1.0f - smoothstep(s_.flatRadius * 0.9f, s_.flatRadius * 1.15f, r));
            }
            // The two strongest, blended.
            uint32_t a = 0, b = 1;
            if (acc[b] > acc[a])
                std::swap(a, b);
            for (uint32_t l = 2; l < LayerCount; ++l) {
                if (acc[l] > acc[a]) {
                    b = a;
                    a = l;
                } else if (acc[l] > acc[b]) {
                    b = l;
                }
            }
            const float sum = acc[a] + acc[b];
            const uint32_t weightB = sum > 0.0f ? uint32_t(std::lround(255.0f * acc[b] / sum)) : 0u;
            materials[o] = terrain::packMaterial(a, weightB ? b : a, weightB);
        }
}

WorldPoint WorldGenerator::at(double x, double z) const
{
    WorldPoint p;
    const Climate c = climateAt(x, z);
    float w[kClimateBiomes];
    p.height = groundAt(x, z, c, w);
    p.temperature = c.temperature;
    p.moisture = c.moisture;
    p.land = smoothstep(-0.05f, 0.12f, c.continent);
    p.mountains = c.mountains;
    uint32_t best = 0;
    for (uint32_t b = 1; b < kClimateBiomes; ++b)
        if (w[b] > w[best])
            best = b;
    p.biome = kClimateBiome[best];
    if (p.height < s_.seaLevel - 0.5f)
        p.biome = Biome::Ocean;
    else if (p.land < 0.98f && p.height < s_.seaLevel + 3.0f)
        p.biome = Biome::Beach;
    else if (c.mountains > 0.45f && p.height > s_.seaLevel + 90.0f)
        p.biome = Biome::Mountains;
    return p;
}

void WorldGenerator::map(double cx, double cz, double metres, uint32_t w, uint32_t h, uint8_t* rgba) const
{
    // Points one pixel apart (and a row and column more, for the shading).
    std::vector<WorldPoint> points(size_t(w + 1) * (h + 1));
    std::atomic<uint32_t> next = 0;
    auto work = [&] {
        for (uint32_t j; (j = next++) <= h;)
            for (uint32_t i = 0; i <= w; ++i)
                points[size_t(j) * (w + 1) + i] = at(cx + (double(i) - 0.5 * w) * metres, cz + (double(j) - 0.5 * h) * metres);
    };
    std::vector<std::thread> threads(std::clamp(std::thread::hardware_concurrency(), 1u, 16u) - 1);
    for (std::thread& t : threads)
        t = std::thread(work);
    work();
    for (std::thread& t : threads)
        t.join();
    static const float kColour[uint32_t(Biome::Count)][3] = {
        {0.10f, 0.28f, 0.52f},  // ocean (deeper: darker)
        {0.86f, 0.80f, 0.58f},  // beach
        {0.45f, 0.66f, 0.30f},  // meadow
        {0.22f, 0.44f, 0.20f},  // forest
        {0.88f, 0.76f, 0.50f},  // desert
        {0.78f, 0.46f, 0.30f},  // badlands
        {0.86f, 0.89f, 0.90f},  // tundra
        {0.40f, 0.48f, 0.28f},  // wetland
        {0.52f, 0.50f, 0.48f},  // mountains
    };
    for (uint32_t j = 0; j < h; ++j)
        for (uint32_t i = 0; i < w; ++i) {
            const WorldPoint& p = points[size_t(j) * (w + 1) + i];
            const float* c = kColour[uint32_t(p.biome)];
            float r = c[0], g = c[1], b = c[2];
            if (p.biome == Biome::Ocean) {
                const float depth = std::clamp((s_.seaLevel - p.height) / 80.0f, 0.0f, 1.0f);
                r *= 1.3f - 0.6f * depth, g *= 1.3f - 0.6f * depth, b *= 1.3f - 0.5f * depth;
            } else {
                if (p.biome == Biome::Mountains && p.height > 180.0f + 260.0f * p.temperature)
                    r = g = b = 0.93f;  // (snow)
                // Light from the north-west.
                const float dx = (points[size_t(j) * (w + 1) + i + 1].height - p.height) / float(metres);
                const float dz = (points[size_t(j + 1) * (w + 1) + i].height - p.height) / float(metres);
                const float shade = std::clamp(1.0f - 1.6f * (dx + dz), 0.55f, 1.35f);
                r *= shade, g *= shade, b *= shade;
            }
            uint8_t* o = rgba + (size_t(j) * w + i) * 4;
            o[0] = uint8_t(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
            o[1] = uint8_t(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
            o[2] = uint8_t(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
            o[3] = 255;
        }
}

std::string WorldGenerator::layersJson() const
{
    if (!s_.layers.empty())
        return s_.layers;
    // In WorldGenerator::Layer's order.
    return R"([
        {"name": "Grass", "generated": "grass", "seed": 1},
        {"name": "Dry grass", "generated": "grass", "seed": 2, "tint": [1.18, 1.02, 0.55]},
        {"name": "Forest floor", "generated": "dirt", "seed": 3, "tint": [0.62, 0.66, 0.42]},
        {"name": "Dirt", "generated": "dirt", "seed": 4},
        {"name": "Rock", "generated": "rock", "seed": 5, "tileSize": 6},
        {"name": "Red rock", "generated": "rock", "seed": 6, "tileSize": 6, "tint": [1.3, 0.78, 0.56]},
        {"name": "Sand", "generated": "sand", "seed": 7},
        {"name": "Snow", "generated": "snow", "seed": 8},
        {"name": "Mud", "generated": "dirt", "seed": 9, "tint": [0.55, 0.5, 0.42], "roughness": 0.6},
        {"name": "Seabed", "generated": "sand", "seed": 10, "tint": [0.72, 0.76, 0.7]}
    ])";
}

std::string WorldGenerator::scatterJson() const
{
    if (!s_.scatter.empty())
        return s_.scatter;
    // On the rock layers (4 rock, 5 red rock): boulders and scree; tall rocks in the badlands and
    // the desert (red rock, sand); a boulder here and there anywhere.
    return R"([
        {"name": "Boulders", "seed": 11, "assets": [{"mesh": "rock_boulder_a", "weight": 1, "scaleMin": 0.5, "scaleMax": 1.8, "budget": 12000},
            {"mesh": "rock_boulder_b", "weight": 1, "scaleMin": 0.5, "scaleMax": 1.6, "budget": 12000},
            {"mesh": "rock_boulder_c", "weight": 0.7, "scaleMin": 0.4, "scaleMax": 1.4, "budget": 8000}],
            "density": 0.006, "drawDistance": 450, "materialLayers": [4, 5], "materialMin": 0.4, "slopeMax": 40, "clumpAmount": 0.6,
            "clumpScale": 50, "clumpThreshold": 0.5, "align": 0.6, "tilt": 12, "sink": 0.3, "tintVariation": 0.2, "collision": true,
            "terrainLayer": 4, "baseBlend": 0.8},
        {"name": "Scree", "seed": 12, "assets": [{"mesh": "rock_boulder_a", "weight": 1, "scaleMin": 0.08, "scaleMax": 0.3, "budget": 30000},
            {"mesh": "rock_boulder_c", "weight": 1, "scaleMin": 0.06, "scaleMax": 0.25, "budget": 30000}],
            "density": 0.06, "drawDistance": 90, "materialLayers": [4, 5], "materialMin": 0.5, "slopeMin": 20, "slopeMax": 45,
            "clumpAmount": 0.8, "clumpScale": 25, "clumpThreshold": 0.6, "align": 1, "tilt": 20, "sink": 0.12, "tintVariation": 0.25,
            "terrainLayer": 4, "baseBlend": 0.15},
        {"name": "Spires", "seed": 13, "assets": [{"mesh": "rock_spire_a", "weight": 1, "scaleMin": 0.8, "scaleMax": 1.6, "budget": 3000},
            {"mesh": "rock_spire_b", "weight": 1, "scaleMin": 0.7, "scaleMax": 1.4, "budget": 3000},
            {"mesh": "rock_arch", "weight": 0.2, "scaleMin": 0.8, "scaleMax": 1.3, "budget": 1000}],
            "density": 0.0005, "drawDistance": 1500, "materialLayers": [5, 6], "materialMin": 0.5, "slopeMax": 22, "clumpAmount": 0.7,
            "clumpScale": 300, "clumpThreshold": 0.5, "align": 0.2, "tilt": 6, "sink": 0.4, "tintVariation": 0.1, "collision": true,
            "terrainLayer": 5, "baseBlend": 1.5},
        {"name": "Stray boulders", "seed": 14, "assets": [{"mesh": "rock_boulder_b", "weight": 1, "scaleMin": 0.4, "scaleMax": 1.2, "budget": 6000},
            {"mesh": "rock_boulder_c", "weight": 1, "scaleMin": 0.3, "scaleMax": 1.0, "budget": 6000}],
            "density": 0.0008, "drawDistance": 400, "materialLayers": [0, 1, 2, 3], "materialMin": 0.5, "slopeMax": 25, "clumpAmount": 0.5,
            "clumpScale": 120, "clumpThreshold": 0.55, "align": 0.7, "tilt": 10, "sink": 0.3, "tintVariation": 0.2, "collision": true,
            "terrainLayer": 4, "baseBlend": 0.6}
    ])";
}

std::shared_ptr<WorldGenerator> makeWorldGenerator(const Json& j)
{
    WorldGenSettings s;
    s.seed = uint32_t(j.getNumber("seed", 1.0));
    s.seaLevel = float(j.getNumber("seaLevel", 0.0));
    s.startRadius = float(j.getNumber("startRadius", 900.0));
    s.scale = float(j.getNumber("scale", 1.0));
    s.flatRadius = float(j.getNumber("flatRadius", 0.0));
    if (const Json* scatter = j.get("scatter"); scatter && scatter->type == Json::Type::Array)
        s.scatter = scatter->dump(0);
    if (const Json* layers = j.get("layers"); layers && layers->type == Json::Type::Array)
        s.layers = layers->dump(0);
    return std::make_shared<WorldGenerator>(s);
}

}  // namespace fx
