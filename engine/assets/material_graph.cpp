#include "assets/material_graph.h"

#include "core/dmath.h"
#include "core/jobs.h"
#include "core/json.h"

#include <SDL3/SDL.h>
#include <TaskScheduler.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <map>
#include <stdexcept>

namespace fx::matgraph {

namespace {

// ---- The node library. The order is the Op enum's (below): a node's spec is kNodes[int(op)].

constexpr PortSpec kInIn[] = {{"in", 0, true}};
constexpr PortSpec kInHeight[] = {{"height", 1, true}};
constexpr PortSpec kInWarp[] = {{"in", 0, true}, {"map", 1, false}};
constexpr PortSpec kInBlend[] = {{"a", 0, true}, {"b", 0, true}, {"mask", 1, false}};
constexpr PortSpec kInMath[] = {{"a", 0, false}, {"b", 0, false}};
constexpr PortSpec kInMix[] = {{"a", 0, false}, {"b", 0, false}, {"t", 1, false}};
constexpr PortSpec kInCombine[] = {{"r", 1, false}, {"g", 1, false}, {"b", 1, false}, {"a", 1, false}};
constexpr PortSpec kInOutput[] = {{"baseColor", 4, false}, {"normal", 4, false}, {"metallic", 1, false},
                                  {"roughness", 1, false}, {"occlusion", 1, false}, {"height", 1, false},
                                  {"emissive", 4, false}};
constexpr PortSpec kOutColor[] = {{"color", 4, false}};
constexpr PortSpec kOutValue[] = {{"value", 1, false}};
constexpr PortSpec kOutBricks[] = {{"value", 1, false}, {"mask", 1, false}};
constexpr PortSpec kOutNormal[] = {{"normal", 4, false}};
constexpr PortSpec kOutOut[] = {{"out", 0, false}};
constexpr PortSpec kOutHsv[] = {{"out", 4, false}};
constexpr PortSpec kOutSplit[] = {{"r", 1, false}, {"g", 1, false}, {"b", 1, false}, {"a", 1, false}};

constexpr ParamSpec kUniformParams[] = {{"color", ParamType::Color, {1, 1, 1, 1}, 0, 0, nullptr}};
constexpr ParamSpec kPerlinParams[] = {{"cells", ParamType::Int, {4}, 1, 64, nullptr}};
constexpr ParamSpec kFbmParams[] = {{"cells", ParamType::Int, {4}, 1, 64, nullptr},
                                    {"octaves", ParamType::Int, {5}, 1, 8, nullptr},
                                    {"gain", ParamType::Number, {0.5f}, 0, 1, nullptr}};
constexpr ParamSpec kVoronoiParams[] = {{"cells", ParamType::Int, {4}, 1, 64, nullptr},
                                        {"mode", ParamType::Choice, {0}, 0, 2, "f1|edges|random"}};
constexpr ParamSpec kGradientParams[] = {{"angle", ParamType::Number, {0}, -360, 360, nullptr},
                                         {"repeats", ParamType::Int, {1}, 1, 64, nullptr},
                                         {"wave", ParamType::Choice, {0}, 0, 1, "triangle|sine"}};
constexpr ParamSpec kRadialParams[] = {{"x", ParamType::Number, {0.5f}, 0, 1, nullptr},
                                       {"y", ParamType::Number, {0.5f}, 0, 1, nullptr},
                                       {"radius", ParamType::Number, {0.5f}, 0.001f, 1, nullptr}};
constexpr ParamSpec kBricksParams[] = {{"columns", ParamType::Int, {4}, 1, 64, nullptr},
                                       {"rows", ParamType::Int, {8}, 1, 64, nullptr},
                                       {"mortar", ParamType::Number, {0.08f}, 0, 0.45f, nullptr},
                                       {"offset", ParamType::Number, {0.5f}, 0, 1, nullptr},
                                       {"variation", ParamType::Number, {0.3f}, 0, 1, nullptr},
                                       {"mortarValue", ParamType::Number, {0.2f}, 0, 1, nullptr}};
constexpr ParamSpec kCheckerParams[] = {{"columns", ParamType::Int, {4}, 1, 64, nullptr},
                                        {"rows", ParamType::Int, {4}, 1, 64, nullptr},
                                        {"softness", ParamType::Number, {0}, 0, 0.5f, nullptr}};
constexpr ParamSpec kCircleParams[] = {{"x", ParamType::Number, {0.5f}, 0, 1, nullptr},
                                       {"y", ParamType::Number, {0.5f}, 0, 1, nullptr},
                                       {"radius", ParamType::Number, {0.25f}, 0, 0.5f, nullptr},
                                       {"softness", ParamType::Number, {0.02f}, 0, 0.5f, nullptr}};
constexpr ParamSpec kPolygonParams[] = {{"x", ParamType::Number, {0.5f}, 0, 1, nullptr},
                                        {"y", ParamType::Number, {0.5f}, 0, 1, nullptr},
                                        {"radius", ParamType::Number, {0.3f}, 0, 0.5f, nullptr},
                                        {"sides", ParamType::Int, {6}, 3, 16, nullptr},
                                        {"rotation", ParamType::Number, {0}, -360, 360, nullptr},
                                        {"softness", ParamType::Number, {0.01f}, 0, 0.5f, nullptr}};
constexpr ParamSpec kLevelsParams[] = {{"inLow", ParamType::Number, {0}, -10, 10, nullptr},
                                       {"inHigh", ParamType::Number, {1}, -10, 10, nullptr},
                                       {"gamma", ParamType::Number, {1}, 0.01f, 10, nullptr},
                                       {"outLow", ParamType::Number, {0}, -10, 10, nullptr},
                                       {"outHigh", ParamType::Number, {1}, -10, 10, nullptr}};
constexpr ParamSpec kBlurParams[] = {{"radius", ParamType::Number, {4}, 0, 64, nullptr}};
constexpr ParamSpec kWarpParams[] = {{"strength", ParamType::Number, {0.05f}, -1, 1, nullptr}};
constexpr ParamSpec kTransformParams[] = {{"offsetX", ParamType::Number, {0}, -1, 1, nullptr},
                                          {"offsetY", ParamType::Number, {0}, -1, 1, nullptr},
                                          {"scaleX", ParamType::Number, {1}, 0.01f, 100, nullptr},
                                          {"scaleY", ParamType::Number, {1}, 0.01f, 100, nullptr},
                                          {"rotate", ParamType::Number, {0}, -360, 360, nullptr}};
constexpr ParamSpec kNormalParams[] = {{"strength", ParamType::Number, {0.1f}, 0, 20, nullptr}};
constexpr ParamSpec kAoParams[] = {{"radius", ParamType::Number, {0.05f}, 0.001f, 0.5f, nullptr},
                                   {"strength", ParamType::Number, {1}, 0, 4, nullptr}};
constexpr ParamSpec kRampParams[] = {{"stops", ParamType::Stops, {0}, 0, 0, nullptr}};
constexpr ParamSpec kHsvParams[] = {{"hue", ParamType::Number, {0}, -180, 180, nullptr},
                                    {"saturation", ParamType::Number, {1}, 0, 4, nullptr},
                                    {"brightness", ParamType::Number, {1}, 0, 4, nullptr}};
constexpr ParamSpec kBlendParams[] = {
    {"mode", ParamType::Choice, {0}, 0, 7, "normal|multiply|add|subtract|overlay|screen|min|max"},
    {"opacity", ParamType::Number, {1}, 0, 1, nullptr}};
constexpr ParamSpec kMathParams[] = {
    {"op", ParamType::Choice, {0}, 0, 9, "add|subtract|multiply|divide|min|max|power|modulo|abs|sine"},
    {"b", ParamType::Number, {1}, -100, 100, nullptr}};
constexpr ParamSpec kClampParams[] = {{"min", ParamType::Number, {0}, -10, 10, nullptr},
                                      {"max", ParamType::Number, {1}, -10, 10, nullptr}};
constexpr ParamSpec kMixParams[] = {{"factor", ParamType::Number, {0.5f}, 0, 1, nullptr}};

// (The order of this table is the Op enum's.)
enum class Op : uint8_t {
    Uniform, Perlin, Fbm, Voronoi, White, Gradient, Radial, Bricks, Checker, Circle, Polygon,
    Levels, Invert, Blur, Warp, Transform, NormalFromHeight, Ao,
    Ramp, Hsv, Grayscale, Split, Combine,
    Blend, Math, Clamp, Mix,
    Output,
    Count
};

constexpr NodeSpec kNodes[] = {
    {"uniform", "generator", "Uniform colour", "one colour everywhere", {}, kOutColor, kUniformParams},
    {"perlin", "generator", "Perlin noise", "gradient noise, cells across the image", {}, kOutValue, kPerlinParams},
    {"fbm", "generator", "Fractal noise", "perlin octaves, each twice the last and gain times as strong", {},
     kOutValue, kFbmParams},
    {"voronoi", "generator", "Voronoi", "cells around jittered points: distance (f1), edges or a random id", {},
     kOutValue, kVoronoiParams},
    {"white", "generator", "White noise", "a random value for each pixel", {}, kOutValue, {}},
    {"gradient", "generator", "Gradient", "a linear wave across the image (triangle or sine)", {}, kOutValue,
     kGradientParams},
    {"radial", "generator", "Radial gradient", "1 at the centre, 0 at the radius", {}, kOutValue, kRadialParams},
    {"bricks", "generator", "Bricks", "a running-bond brick wall: value (bricks, mortar) and mask", {}, kOutBricks,
     kBricksParams},
    {"checker", "generator", "Checker", "tiles of two values, softened at their edges", {}, kOutValue,
     kCheckerParams},
    {"circle", "generator", "Circle", "a soft disc", {}, kOutValue, kCircleParams},
    {"polygon", "generator", "Polygon", "a regular polygon (3 to 16 sides)", {}, kOutValue, kPolygonParams},
    {"levels", "filter", "Levels", "input range and gamma, then output range", kInIn, kOutOut, kLevelsParams},
    {"invert", "filter", "Invert", "1 minus the colour (alpha kept) or the value", kInIn, kOutOut, {}},
    {"blur", "filter", "Blur", "a box blur that wraps at the edges; radius in 1/1024 of the size", kInIn, kOutOut,
     kBlurParams},
    {"warp", "filter", "Warp", "shifts the input by a map (its red and green, or its value)", kInWarp, kOutOut,
     kWarpParams},
    {"transform", "filter", "Transform", "offset, scale (2: the pattern twice as big) and rotation; wraps", kInIn,
     kOutOut, kTransformParams},
    {"normal_from_height", "filter", "Normal from height", "a tangent-space normal map from a height", kInHeight,
     kOutNormal, kNormalParams},
    {"ambient_occlusion", "filter", "Ambient occlusion", "a simple occlusion from a height: crevices darken",
     kInHeight, kOutValue, kAoParams},
    {"ramp", "colour", "Colour ramp", "a gradient map: the value (or luminance) to colour stops", kInIn, kOutColor,
     kRampParams},
    {"hsv", "colour", "Hue, saturation, brightness", "shifts the hue and scales saturation and brightness", kInIn,
     kOutHsv, kHsvParams},
    {"grayscale", "colour", "Grayscale", "the luminance as a value", kInIn, kOutValue, {}},
    {"split", "colour", "Channel split", "red, green, blue and alpha as values", kInIn, kOutSplit, {}},
    {"combine", "colour", "Channel combine", "four values as red, green, blue and alpha (missing: 0, 0, 0, 1)",
     kInCombine, kOutColor, {}},
    {"blend", "math", "Blend", "b over a with a blend mode, an opacity and a mask", kInBlend, kOutOut, kBlendParams},
    {"math", "math", "Math", "a value operation: a with b (or the parameter b)", kInMath, kOutValue, kMathParams},
    {"clamp", "math", "Clamp", "limits the values to min..max", kInIn, kOutOut, kClampParams},
    {"mix", "math", "Mix", "a to b by the mask t (or the factor)", kInMix, kOutOut, kMixParams},
    {"output", "output", "Output", "the material's maps: each input is one map", kInOutput, {}, {}},
};
static_assert(std::size(kNodes) == size_t(Op::Count), "the node table and Op must match");

// The map slots' channels (their order is MapSlot's, the output node's inputs').
constexpr uint8_t kSlotChannels[size_t(MapSlot::Count)] = {4, 4, 1, 1, 1, 1, 4};

// ---- Plan: the checked graph, in evaluation order.

struct CNode {
    std::string id;
    Op op = Op::Uniform;
    const NodeSpec* spec = nullptr;
    std::vector<std::array<float, 4>> values;  // by the spec's parameters (a Color: rgba; else [0])
    std::vector<std::array<float, 5>> stops;   // (a Stops parameter) position, rgba; sorted
    std::vector<int> src;                      // by input port: the plan node it reads (-1: unlinked)
    std::vector<int> srcPort;                  // by input port: that node's output port
};

}  // namespace

class CompiledMaterialGraph {
public:
    std::vector<CNode> nodes;  // inputs before their users
    int output = -1;           // the output node, -1 for none
};

namespace {

// ---- Small helpers.

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
float clamp01(float v) { return clampf(v, 0.0f, 1.0f); }

float smoothstep(float e0, float e1, float x)
{
    if (e1 <= e0)
        return x < e0 ? 0.0f : 1.0f;
    const float t = clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

int wrapi(int v, int n)
{
    v %= n;
    return v < 0 ? v + n : v;
}

// Integer hashes: the same bits on every machine and thread (the noise and the bricks depend on them).
uint32_t mix32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

uint32_t hash3(int x, int y, uint32_t seed, uint32_t salt)
{
    uint32_t h = mix32(seed ^ 0x9e3779b9U);
    h = mix32(h ^ uint32_t(x));
    h = mix32(h ^ (uint32_t(y) * 0x85ebca6bU));
    return mix32(h + salt * 0xc2b2ae35U);
}

float unitOf(uint32_t h) { return float(h >> 8) * (1.0f / 16777216.0f); }

constexpr float kHalfSqrt2 = 0.70710678f;
constexpr float kPi = 3.14159265358979323846f;

// Gradient directions by hash (8 of them: whole numbers of the same arithmetic on every machine).
constexpr float kGrad[8][2] = {{1, 0},
                               {kHalfSqrt2, kHalfSqrt2},
                               {0, 1},
                               {-kHalfSqrt2, kHalfSqrt2},
                               {-1, 0},
                               {-kHalfSqrt2, -kHalfSqrt2},
                               {0, -1},
                               {kHalfSqrt2, -kHalfSqrt2}};

float fade(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }

// Perlin noise on a lattice of `period` cells that wraps: its value at (u, v) (in cells) is the same
// as at (u + period, v), so a noise over the image's size, period cells across, tiles.
float perlinPeriodic(float u, float v, int period, uint32_t seed)
{
    const int x0 = int(std::floor(u)), y0 = int(std::floor(v));
    const float fx = u - float(x0), fy = v - float(y0);
    float n[2][2];
    for (int j = 0; j < 2; ++j)
        for (int i = 0; i < 2; ++i) {
            const uint32_t h = hash3(wrapi(x0 + i, period), wrapi(y0 + j, period), seed, 0);
            const float* g = kGrad[h & 7];
            n[j][i] = g[0] * (fx - float(i)) + g[1] * (fy - float(j));
        }
    const float sx = fade(fx), sy = fade(fy);
    const float top = n[0][0] + (n[0][1] - n[0][0]) * sx;
    const float bottom = n[1][0] + (n[1][1] - n[1][0]) * sx;
    return top + (bottom - top) * sy;
}

// The noise (roughly -0.71..0.71) as a value 0..1.
float noiseValue(float raw) { return clamp01(0.5f + kHalfSqrt2 * raw); }

// The difference of two wrapping coordinates, -0.5..0.5.
float wrapDiff(float d) { return d - std::round(d); }

// ---- Images and pixels.

Image makeImage(int size, int channels)
{
    Image im;
    im.size = size;
    im.channels = channels;
    im.px.assign(size_t(size) * size * channels, 0.0f);
    return im;
}

float luma(const float* p) { return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]; }

// Pixel i (row-major) as RGBA: a value is grey, opaque.
void rgbaOf(const Image& im, size_t i, float* out)
{
    if (im.channels == 4) {
        const float* p = &im.px[i * 4];
        out[0] = p[0], out[1] = p[1], out[2] = p[2], out[3] = p[3];
    } else {
        out[0] = out[1] = out[2] = im.px[i], out[3] = 1.0f;
    }
}

// Pixel i as a value: a colour's luminance.
float valueOf(const Image& im, size_t i) { return im.channels == 4 ? luma(&im.px[i * 4]) : im.px[i]; }

// Bilinear, wrapping, at index coordinates (pixel i's centre is at i): `im.channels` values out.
void sampleAt(const Image& im, float fx, float fy, float* out)
{
    const int n = im.size, c = im.channels;
    const float x0f = std::floor(fx), y0f = std::floor(fy);
    const float tx = fx - x0f, ty = fy - y0f;
    const int x0 = wrapi(int(x0f), n), x1 = wrapi(int(x0f) + 1, n);
    const int y0 = wrapi(int(y0f), n), y1 = wrapi(int(y0f) + 1, n);
    const size_t i00 = size_t(y0) * n + x0, i10 = size_t(y0) * n + x1;
    const size_t i01 = size_t(y1) * n + x0, i11 = size_t(y1) * n + x1;
    for (int k = 0; k < c; ++k) {
        const float top = im.px[i00 * c + k] + (im.px[i10 * c + k] - im.px[i00 * c + k]) * tx;
        const float bottom = im.px[i01 * c + k] + (im.px[i11 * c + k] - im.px[i01 * c + k]) * tx;
        out[k] = top + (bottom - top) * ty;
    }
}

Image toChannels(const Image& src, int channels)
{
    if (src.channels == channels)
        return src;
    Image out = makeImage(src.size, channels);
    const size_t count = size_t(src.size) * src.size;
    for (size_t i = 0; i < count; ++i) {
        if (channels == 4)
            rgbaOf(src, i, &out.px[i * 4]);
        else
            out.px[i] = valueOf(src, i);
    }
    return out;
}

// ---- Threads: the rows are independent, so the result is the same on any number of threads.

template <class F>
void parallelRows(bool serial, int rows, F&& fn)
{
    if (serial || rows <= 1) {
        for (int y = 0; y < rows; ++y)
            fn(y);
        return;
    }
    jobs::init();
    enki::TaskSet task(uint32_t(rows), [&fn](enki::TaskSetPartition range, uint32_t) {
        dmath::setupFloatingPoint();  // (the same float state as the calling thread's)
        for (uint32_t y = range.start; y < range.end; ++y)
            fn(int(y));
    });
    jobs::scheduler().AddTaskSetToPipe(&task);
    jobs::scheduler().WaitforTask(&task);
}

struct Env {
    int size = 0;
    uint32_t seed = 0;
    bool serial = false;
};

// ---- Node parameters.

size_t paramIndex(const CNode& n, const char* name)
{
    for (size_t k = 0; k < n.spec->params.size(); ++k)
        if (std::strcmp(n.spec->params[k].name, name) == 0)
            return k;
    return SIZE_MAX;
}

float num(const CNode& n, const char* name)
{
    const size_t k = paramIndex(n, name);
    return k == SIZE_MAX ? 0.0f : n.values[k][0];
}

int whole(const CNode& n, const char* name) { return int(std::lround(num(n, name))); }

void rgbaParam(const CNode& n, const char* name, float* out)
{
    const size_t k = paramIndex(n, name);
    for (int c = 0; c < 4; ++c)
        out[c] = k == SIZE_MAX ? 0.0f : n.values[k][c];
}

// ---- Generators.

Image uniformNode(const CNode& n, const Env& env)
{
    Image out = makeImage(env.size, 4);
    float c[4];
    rgbaParam(n, "color", c);
    for (size_t i = 0; i < size_t(env.size) * env.size; ++i)
        std::memcpy(&out.px[i * 4], c, sizeof c);
    return out;
}

Image perlinNode(const CNode& n, const Env& env)
{
    const int cells = whole(n, "cells");
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float u = (float(x) + 0.5f) / float(size) * float(cells);
            const float v = (float(y) + 0.5f) / float(size) * float(cells);
            out.px[size_t(y) * size + x] = noiseValue(perlinPeriodic(u, v, cells, env.seed));
        }
    });
    return out;
}

Image fbmNode(const CNode& n, const Env& env)
{
    const int cells = whole(n, "cells"), octaves = whole(n, "octaves");
    const float gain = num(n, "gain");
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float u = (float(x) + 0.5f) / float(size) * float(cells);
            const float v = (float(y) + 0.5f) / float(size) * float(cells);
            float sum = 0.0f, total = 0.0f, amp = 1.0f;
            for (int o = 0; o < octaves; ++o) {
                const float f = float(1 << o);
                sum += amp * perlinPeriodic(u * f, v * f, cells << o, env.seed ^ (uint32_t(o) * 0x9e3779b9U));
                total += amp;
                amp *= gain;
            }
            out.px[size_t(y) * size + x] = noiseValue(total > 0.0f ? sum / total : 0.0f);
        }
    });
    return out;
}

Image voronoiNode(const CNode& n, const Env& env)
{
    const int cells = whole(n, "cells");
    const int mode = whole(n, "mode");  // 0 f1, 1 edges, 2 random
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float u = (float(x) + 0.5f) / float(size) * float(cells);
            const float v = (float(y) + 0.5f) / float(size) * float(cells);
            const int ci = int(std::floor(u)), cj = int(std::floor(v));
            float f1 = 1e30f, f2 = 1e30f;
            uint32_t nearest = 0;
            for (int dj = -1; dj <= 1; ++dj)
                for (int di = -1; di <= 1; ++di) {
                    const int cx = ci + di, cy = cj + dj;
                    const uint32_t h = hash3(wrapi(cx, cells), wrapi(cy, cells), env.seed, 0x7u);
                    const float px = float(cx) + unitOf(h), py = float(cy) + unitOf(mix32(h ^ 0x5bd1e995U));
                    const float d = std::sqrt((px - u) * (px - u) + (py - v) * (py - v));
                    if (d < f1) {
                        f2 = f1;
                        f1 = d;
                        nearest = h;
                    } else if (d < f2) {
                        f2 = d;
                    }
                }
            float value;
            if (mode == 0)
                value = clamp01(f1 * kHalfSqrt2);
            else if (mode == 1)
                value = clamp01((f2 - f1) * 2.0f);
            else
                value = unitOf(nearest);
            out.px[size_t(y) * size + x] = value;
        }
    });
    return out;
}

Image whiteNode(const Env& env)
{
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x)
            out.px[size_t(y) * size + x] = unitOf(hash3(x, y, env.seed, 0x51u));
    });
    return out;
}

Image gradientNode(const CNode& n, const Env& env)
{
    const float angle = num(n, "angle") * kPi / 180.0f;
    const float repeats = float(whole(n, "repeats"));
    const bool sine = whole(n, "wave") == 1;
    // A wave whose whole periods fit the image: its wave vector is whole numbers, so it tiles.
    const float kx = std::round(repeats * std::cos(angle)), ky = std::round(repeats * std::sin(angle));
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float t = (float(x) + 0.5f) / float(size) * kx + (float(y) + 0.5f) / float(size) * ky;
            const float f = t - std::floor(t);
            out.px[size_t(y) * size + x] = sine ? 0.5f - 0.5f * std::cos(2.0f * kPi * f) : 1.0f - std::fabs(2.0f * f - 1.0f);
        }
    });
    return out;
}

Image radialNode(const CNode& n, const Env& env)
{
    const float cx = num(n, "x"), cy = num(n, "y"), radius = num(n, "radius");
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float dx = wrapDiff((float(x) + 0.5f) / float(size) - cx);
            const float dy = wrapDiff((float(y) + 0.5f) / float(size) - cy);
            out.px[size_t(y) * size + x] = clamp01(1.0f - std::sqrt(dx * dx + dy * dy) / radius);
        }
    });
    return out;
}

// Bricks: a running bond (every other row shifted by `offset` of a brick). The row count is rounded
// up to even so the shift alternates across the wrap.
void bricksNode(const CNode& n, const Env& env, Image& value, Image& mask)
{
    const int cols = whole(n, "columns");
    int rows = whole(n, "rows");
    rows += rows & 1;
    const float mortar = num(n, "mortar"), offset = num(n, "offset"), variation = num(n, "variation");
    const float mortarValue = num(n, "mortarValue");
    const int size = env.size;
    value = makeImage(size, 1);
    mask = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        const float fr = (float(y) + 0.5f) / float(size) * float(rows);
        const float fv = fr - std::floor(fr);
        const int row = wrapi(int(std::floor(fr)), rows);
        const float shift = (row & 1) ? offset : 0.0f;
        for (int x = 0; x < size; ++x) {
            const float uc = (float(x) + 0.5f) / float(size) * float(cols) + shift;
            const float fc = std::floor(uc);
            const float fu = uc - fc;
            const int col = wrapi(int(fc), cols);
            const bool inside = fu >= mortar && fu <= 1.0f - mortar && fv >= mortar && fv <= 1.0f - mortar;
            const size_t i = size_t(y) * size + x;
            value.px[i] = inside ? 1.0f - variation * unitOf(hash3(col, row, env.seed, 0x3u)) : mortarValue;
            mask.px[i] = inside ? 1.0f : 0.0f;
        }
    });
}

Image checkerNode(const CNode& n, const Env& env)
{
    int cols = whole(n, "columns"), rows = whole(n, "rows");
    cols += cols & 1;  // (even, so the pattern tiles)
    rows += rows & 1;
    const float softness = num(n, "softness");
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float u = (float(x) + 0.5f) / float(size) * float(cols);
            const float v = (float(y) + 0.5f) / float(size) * float(rows);
            const float cu = std::floor(u), cv = std::floor(v);
            const float fu = u - cu, fv = v - cv;
            const int parity = (wrapi(int(cu), cols) + wrapi(int(cv), rows)) & 1;
            const float edge = std::min(std::min(fu, 1.0f - fu), std::min(fv, 1.0f - fv));
            const float k = softness > 0.0f ? smoothstep(0.0f, softness, edge) : 1.0f;
            out.px[size_t(y) * size + x] = 0.5f + (float(parity) - 0.5f) * k;
        }
    });
    return out;
}

Image circleNode(const CNode& n, const Env& env)
{
    const float cx = num(n, "x"), cy = num(n, "y"), radius = num(n, "radius"), soft = num(n, "softness");
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float dx = wrapDiff((float(x) + 0.5f) / float(size) - cx);
            const float dy = wrapDiff((float(y) + 0.5f) / float(size) - cy);
            const float d = std::sqrt(dx * dx + dy * dy);
            out.px[size_t(y) * size + x] = soft > 0.0f ? 1.0f - smoothstep(radius - soft, radius + soft, d)
                                                        : (d < radius ? 1.0f : 0.0f);
        }
    });
    return out;
}

Image polygonNode(const CNode& n, const Env& env)
{
    const float cx = num(n, "x"), cy = num(n, "y"), radius = num(n, "radius"), soft = num(n, "softness");
    const int sides = whole(n, "sides");
    const float rot = num(n, "rotation") * kPi / 180.0f;
    const float rc = std::cos(rot), rs = std::sin(rot);
    const float sector = 2.0f * kPi / float(sides);
    const float apothem = radius * std::cos(kPi / float(sides));
    const int size = env.size;
    Image out = makeImage(size, 1);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float dx = wrapDiff((float(x) + 0.5f) / float(size) - cx);
            const float dy = wrapDiff((float(y) + 0.5f) / float(size) - cy);
            const float qx = dx * rc + dy * rs, qy = -dx * rs + dy * rc;  // (turned back by the rotation)
            const float len = std::sqrt(qx * qx + qy * qy);
            const float ang = std::atan2(qy, qx);
            const float rel = ang - std::round(ang / sector) * sector;  // from the nearest edge's normal
            const float sdf = len * std::cos(rel) - apothem;
            out.px[size_t(y) * size + x] = soft > 0.0f ? 1.0f - smoothstep(-soft, soft, sdf) : (sdf < 0.0f ? 1.0f : 0.0f);
        }
    });
    return out;
}

// ---- Filters.

// Per pixel: `fn(const float* in, float* out)` over the input's channels (alpha kept on colours).
template <class F>
Image mapPixels(const Image& src, const Env& env, F&& fn)
{
    Image out = makeImage(env.size, src.channels);
    const int c = src.channels;
    parallelRows(env.serial, env.size, [&](int y) {
        for (int x = 0; x < env.size; ++x) {
            const size_t i = size_t(y) * env.size + x;
            fn(&src.px[i * c], &out.px[i * c], i);
        }
    });
    return out;
}

Image levelsNode(const CNode& n, const Env& env, const Image& src)
{
    const float inLow = num(n, "inLow"), inHigh = num(n, "inHigh"), gamma = num(n, "gamma");
    const float outLow = num(n, "outLow"), outHigh = num(n, "outHigh");
    return mapPixels(src, env, [&](const float* in, float* out, size_t) {
        const int colours = src.channels == 4 ? 3 : 1;
        for (int k = 0; k < src.channels; ++k) {
            if (k >= colours) {
                out[k] = in[k];
                continue;
            }
            const float den = inHigh - inLow;
            float t = den != 0.0f ? (in[k] - inLow) / den : (in[k] >= inLow ? 1.0f : 0.0f);
            t = std::pow(clamp01(t), 1.0f / gamma);
            out[k] = outLow + t * (outHigh - outLow);
        }
    });
}

Image invertNode(const Env& env, const Image& src)
{
    return mapPixels(src, env, [&](const float* in, float* out, size_t) {
        const int colours = src.channels == 4 ? 3 : 1;
        for (int k = 0; k < src.channels; ++k)
            out[k] = k < colours ? 1.0f - in[k] : in[k];
    });
}

// One box pass over the rows or the columns, wrapping.
Image boxPass(const Image& src, int r, bool horizontal, const Env& env)
{
    const int n = env.size, c = src.channels;
    Image out = makeImage(n, c);
    const float norm = 1.0f / float(2 * r + 1);
    parallelRows(env.serial, n, [&](int y) {
        for (int x = 0; x < n; ++x) {
            for (int k = 0; k < c; ++k) {
                float s = 0.0f;
                for (int d = -r; d <= r; ++d) {
                    const int sx = horizontal ? wrapi(x + d, n) : x;
                    const int sy = horizontal ? y : wrapi(y + d, n);
                    s += src.px[(size_t(sy) * n + sx) * c + k];
                }
                out.px[(size_t(y) * n + x) * c + k] = s * norm;
            }
        }
    });
    return out;
}

Image blurNode(const CNode& n, const Env& env, const Image& src)
{
    const int r = int(std::lround(num(n, "radius") * float(env.size) / 1024.0f));
    if (r <= 0)
        return src;
    Image a = boxPass(src, r, true, env);
    a = boxPass(a, r, false, env);
    a = boxPass(a, r, true, env);
    return boxPass(a, r, false, env);
}

Image warpNode(const CNode& n, const Env& env, const Image& src, const Image* map)
{
    const float s = num(n, "strength");
    const int c = src.channels;
    Image out = makeImage(env.size, c);
    parallelRows(env.serial, env.size, [&](int y) {
        for (int x = 0; x < env.size; ++x) {
            const size_t i = size_t(y) * env.size + x;
            float dx = 0.0f, dy = 0.0f;
            if (map && map->channels == 4) {
                dx = (map->px[i * 4] - 0.5f) * s;
                dy = (map->px[i * 4 + 1] - 0.5f) * s;
            } else if (map) {
                dx = dy = (map->px[i] - 0.5f) * s;
            }
            sampleAt(src, float(x) + dx * float(env.size), float(y) + dy * float(env.size), &out.px[i * c]);
        }
    });
    return out;
}

Image transformNode(const CNode& n, const Env& env, const Image& src)
{
    const float ox = num(n, "offsetX"), oy = num(n, "offsetY");
    const float sx = num(n, "scaleX"), sy = num(n, "scaleY");
    const float rad = num(n, "rotate") * kPi / 180.0f;
    const float cs = std::cos(rad), sn = std::sin(rad);
    const int c = src.channels, size = env.size;
    Image out = makeImage(size, c);
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float u = (float(x) + 0.5f) / float(size) - 0.5f - ox;
            const float v = (float(y) + 0.5f) / float(size) - 0.5f - oy;
            const float ru = u * cs + v * sn, rv = -u * sn + v * cs;  // (turned back by the rotation)
            const float uin = ru / sx + 0.5f, vin = rv / sy + 0.5f;
            sampleAt(src, uin * float(size) - 0.5f, vin * float(size) - 0.5f, &out.px[(size_t(y) * size + x) * c]);
        }
    });
    return out;
}

Image normalNode(const CNode& n, const Env& env, const Image& height)
{
    // The slope per texel times the size: a height's look doesn't change with the resolution.
    const float k = num(n, "strength") * float(env.size);
    const int size = env.size;
    Image out = makeImage(size, 4);
    const auto h = [&](int x, int y) { return valueOf(height, size_t(wrapi(y, size)) * size + wrapi(x, size)); };
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float dhdx = (h(x + 1, y) - h(x - 1, y)) * 0.5f;
            const float dhdy = (h(x, y + 1) - h(x, y - 1)) * 0.5f;  // (rows count down: +y is the image's bottom)
            float nx = -dhdx * k, ny = dhdy * k, nz = 1.0f;
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            nx /= len, ny /= len, nz /= len;
            float* p = &out.px[(size_t(y) * size + x) * 4];
            p[0] = nx * 0.5f + 0.5f, p[1] = ny * 0.5f + 0.5f, p[2] = nz * 0.5f + 0.5f, p[3] = 1.0f;
        }
    });
    return out;
}

Image aoNode(const CNode& n, const Env& env, const Image& height)
{
    const float rpx = std::max(1.0f, num(n, "radius") * float(env.size));
    const float strength = num(n, "strength");
    const int size = env.size;
    static constexpr float kDirs[8][2] = {{1, 0},
                                          {-1, 0},
                                          {0, 1},
                                          {0, -1},
                                          {kHalfSqrt2, kHalfSqrt2},
                                          {-kHalfSqrt2, kHalfSqrt2},
                                          {kHalfSqrt2, -kHalfSqrt2},
                                          {-kHalfSqrt2, -kHalfSqrt2}};
    Image out = makeImage(size, 1);
    const auto h = [&](int x, int y) { return valueOf(height, size_t(wrapi(y, size)) * size + wrapi(x, size)); };
    parallelRows(env.serial, size, [&](int y) {
        for (int x = 0; x < size; ++x) {
            const float hc = h(x, y);
            float acc = 0.0f;
            for (const float step : {0.5f, 1.0f})
                for (const auto& d : kDirs) {
                    const int sx = int(std::lround(float(x) + d[0] * rpx * step));
                    const int sy = int(std::lround(float(y) + d[1] * rpx * step));
                    acc += std::max(0.0f, h(sx, sy) - hc);
                }
            out.px[size_t(y) * size + x] = clamp01(1.0f - strength * 4.0f * acc / 16.0f);
        }
    });
    return out;
}

// ---- Colour.

Image rampNode(const CNode& n, const Env& env, const Image& src)
{
    std::vector<std::array<float, 5>> st = n.stops;
    if (st.empty())
        st = {{0, 0, 0, 0, 1}, {1, 1, 1, 1, 1}};
    Image out = makeImage(env.size, 4);
    parallelRows(env.serial, env.size, [&](int y) {
        for (int x = 0; x < env.size; ++x) {
            const size_t i = size_t(y) * env.size + x;
            const float t = clamp01(valueOf(src, i));
            float* p = &out.px[i * 4];
            if (t <= st.front()[0]) {
                std::copy(st.front().begin() + 1, st.front().end(), p);
            } else if (t >= st.back()[0]) {
                std::copy(st.back().begin() + 1, st.back().end(), p);
            } else {
                size_t k = 0;
                while (k + 1 < st.size() && t > st[k + 1][0])
                    ++k;
                const float span = st[k + 1][0] - st[k][0];
                const float f = span > 0.0f ? (t - st[k][0]) / span : 1.0f;
                for (int c = 0; c < 4; ++c)
                    p[c] = st[k][c + 1] + (st[k + 1][c + 1] - st[k][c + 1]) * f;
            }
        }
    });
    return out;
}

Image hsvNode(const CNode& n, const Env& env, const Image& src)
{
    const float hue = num(n, "hue"), sat = num(n, "saturation"), bright = num(n, "brightness");
    return mapPixels(src, env, [&](const float* in, float* out, size_t) {
        float r = 0, g = 0, b = 0;
        if (src.channels == 4) {
            r = std::max(in[0], 0.0f), g = std::max(in[1], 0.0f), b = std::max(in[2], 0.0f);
        } else {
            r = g = b = std::max(in[0], 0.0f);
        }
        const float mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b)), d = mx - mn;
        float h = 0.0f;
        if (d > 0.0f) {
            if (mx == r)
                h = (g - b) / d;
            else if (mx == g)
                h = (b - r) / d + 2.0f;
            else
                h = (r - g) / d + 4.0f;
        }
        const float s = clamp01((mx > 0.0f ? d / mx : 0.0f) * sat);
        const float v = mx * bright;
        h = std::fmod(h + hue / 60.0f + 12.0f, 6.0f);
        const float c = v * s, xx = c * (1.0f - std::fabs(std::fmod(h, 2.0f) - 1.0f)), m = v - c;
        float r1 = 0, g1 = 0, b1 = 0;
        switch (int(h)) {
        case 0: r1 = c, g1 = xx; break;
        case 1: r1 = xx, g1 = c; break;
        case 2: g1 = c, b1 = xx; break;
        case 3: g1 = xx, b1 = c; break;
        case 4: r1 = xx, b1 = c; break;
        default: r1 = c, b1 = xx; break;
        }
        out[0] = r1 + m, out[1] = g1 + m, out[2] = b1 + m;
        if (src.channels == 4)
            out[3] = in[3];
    });
}

// ---- Blend and maths.

float blendChannel(int mode, float a, float b)
{
    switch (mode) {
    case 1: return a * b;
    case 2: return a + b;
    case 3: return a - b;
    case 4: return a < 0.5f ? 2.0f * a * b : 1.0f - 2.0f * (1.0f - a) * (1.0f - b);
    case 5: return 1.0f - (1.0f - a) * (1.0f - b);
    case 6: return std::min(a, b);
    case 7: return std::max(a, b);
    default: return b;  // normal
    }
}

Image blendNode(const CNode& n, const Env& env, const Image& a, const Image& b, const Image* mask)
{
    const int mode = whole(n, "mode");
    const float opacity = num(n, "opacity");
    const bool colour = a.channels == 4 || b.channels == 4;
    Image out = makeImage(env.size, colour ? 4 : 1);
    parallelRows(env.serial, env.size, [&](int y) {
        for (int x = 0; x < env.size; ++x) {
            const size_t i = size_t(y) * env.size + x;
            float A[4], B[4];
            rgbaOf(a, i, A);
            rgbaOf(b, i, B);
            const float t = opacity * (mask ? valueOf(*mask, i) : 1.0f) * (b.channels == 4 ? B[3] : 1.0f);
            float r[3];
            for (int k = 0; k < 3; ++k)
                r[k] = A[k] + (blendChannel(mode, A[k], B[k]) - A[k]) * t;
            if (colour) {
                float* p = &out.px[i * 4];
                p[0] = r[0], p[1] = r[1], p[2] = r[2], p[3] = A[3];
            } else {
                out.px[i] = r[0];
            }
        }
    });
    return out;
}

float mathOp(int op, float a, float b)
{
    switch (op) {
    case 0: return a + b;
    case 1: return a - b;
    case 2: return a * b;
    case 3: return b != 0.0f ? a / b : 0.0f;
    case 4: return std::min(a, b);
    case 5: return std::max(a, b);
    case 6: return std::pow(std::max(a, 0.0f), b);
    case 7: return b != 0.0f ? a - b * std::floor(a / b) : 0.0f;
    case 8: return std::fabs(a);
    default: return 0.5f + 0.5f * std::sin(2.0f * kPi * a);
    }
}

Image mathNode(const CNode& n, const Env& env, const Image* a, const Image* b)
{
    const int op = whole(n, "op");
    const float bParam = num(n, "b");
    Image out = makeImage(env.size, 1);
    parallelRows(env.serial, env.size, [&](int y) {
        for (int x = 0; x < env.size; ++x) {
            const size_t i = size_t(y) * env.size + x;
            const float va = a ? valueOf(*a, i) : 0.0f;
            const float vb = b ? valueOf(*b, i) : bParam;
            out.px[i] = mathOp(op, va, vb);
        }
    });
    return out;
}

Image clampNode(const CNode& n, const Env& env, const Image& src)
{
    const float lo = num(n, "min"), hi = num(n, "max");
    return mapPixels(src, env, [&](const float* in, float* out, size_t) {
        for (int k = 0; k < src.channels; ++k)
            out[k] = in[k] < lo ? lo : in[k] > hi ? hi : in[k];
    });
}

Image mixNode(const CNode& n, const Env& env, const Image* a, const Image* b, const Image* t)
{
    const float factor = num(n, "factor");
    const bool colour = (a && a->channels == 4) || (b && b->channels == 4);
    Image out = makeImage(env.size, colour ? 4 : 1);
    parallelRows(env.serial, env.size, [&](int y) {
        for (int x = 0; x < env.size; ++x) {
            const size_t i = size_t(y) * env.size + x;
            float A[4] = {0, 0, 0, 1}, B[4] = {0, 0, 0, 1};
            if (a)
                rgbaOf(*a, i, A);
            if (b)
                rgbaOf(*b, i, B);
            const float f = t ? valueOf(*t, i) : factor;
            if (colour) {
                float* p = &out.px[i * 4];
                for (int k = 0; k < 3; ++k)
                    p[k] = A[k] + (B[k] - A[k]) * f;
                p[3] = A[3];
            } else {
                out.px[i] = A[0] + (B[0] - A[0]) * f;
            }
        }
    });
    return out;
}

// ---- Evaluating one node: its output images, in its output ports' order.

std::vector<Image> evalNode(const CNode& n, const std::vector<const Image*>& in, const Env& env)
{
    const auto input = [&](size_t port) -> const Image* { return port < in.size() ? in[port] : nullptr; };
    std::vector<Image> out;
    switch (n.op) {
    case Op::Uniform: out.push_back(uniformNode(n, env)); break;
    case Op::Perlin: out.push_back(perlinNode(n, env)); break;
    case Op::Fbm: out.push_back(fbmNode(n, env)); break;
    case Op::Voronoi: out.push_back(voronoiNode(n, env)); break;
    case Op::White: out.push_back(whiteNode(env)); break;
    case Op::Gradient: out.push_back(gradientNode(n, env)); break;
    case Op::Radial: out.push_back(radialNode(n, env)); break;
    case Op::Bricks: {
        Image value, mask;
        bricksNode(n, env, value, mask);
        out.push_back(std::move(value));
        out.push_back(std::move(mask));
        break;
    }
    case Op::Checker: out.push_back(checkerNode(n, env)); break;
    case Op::Circle: out.push_back(circleNode(n, env)); break;
    case Op::Polygon: out.push_back(polygonNode(n, env)); break;
    case Op::Levels: out.push_back(levelsNode(n, env, *input(0))); break;
    case Op::Invert: out.push_back(invertNode(env, *input(0))); break;
    case Op::Blur: out.push_back(blurNode(n, env, *input(0))); break;
    case Op::Warp: out.push_back(warpNode(n, env, *input(0), input(1))); break;
    case Op::Transform: out.push_back(transformNode(n, env, *input(0))); break;
    case Op::NormalFromHeight: out.push_back(normalNode(n, env, *input(0))); break;
    case Op::Ao: out.push_back(aoNode(n, env, *input(0))); break;
    case Op::Ramp: out.push_back(rampNode(n, env, *input(0))); break;
    case Op::Hsv: out.push_back(hsvNode(n, env, *input(0))); break;
    case Op::Grayscale: out.push_back(toChannels(*input(0), 1)); break;
    case Op::Split: {
        const Image& src = *input(0);
        const Image rgba = toChannels(src, 4);
        for (int k = 0; k < 4; ++k) {
            Image one = makeImage(env.size, 1);
            for (size_t i = 0; i < one.px.size(); ++i)
                one.px[i] = rgba.px[i * 4 + k];
            out.push_back(std::move(one));
        }
        break;
    }
    case Op::Combine: {
        const float defaults[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        Image rgba = makeImage(env.size, 4);
        for (size_t i = 0; i < size_t(env.size) * env.size; ++i)
            for (int k = 0; k < 4; ++k)
                rgba.px[i * 4 + k] = input(k) ? valueOf(*input(k), i) : defaults[k];
        out.push_back(std::move(rgba));
        break;
    }
    case Op::Blend: out.push_back(blendNode(n, env, *input(0), *input(1), input(2))); break;
    case Op::Math: out.push_back(mathNode(n, env, input(0), input(1))); break;
    case Op::Clamp: out.push_back(clampNode(n, env, *input(0))); break;
    case Op::Mix: out.push_back(mixNode(n, env, input(0), input(1), input(2))); break;
    case Op::Output: break;
    default: break;
    }
    return out;
}

// ---- Compiling.

std::string fmtNum(double v)
{
    char buf[32];
    std::snprintf(buf, sizeof buf, "%g", v);
    return buf;
}

using Errors = std::vector<MaterialGraphError>;

void readParams(const NodeSpec& spec, const Json& params, const std::string& id,
                std::vector<std::array<float, 4>>& values, std::vector<std::array<float, 5>>& stops, Errors& errors)
{
    values.assign(spec.params.size(), {0.0f, 0.0f, 0.0f, 0.0f});
    for (size_t k = 0; k < spec.params.size(); ++k)
        if (spec.params[k].type != ParamType::Color)
            values[k][0] = spec.params[k].def[0];
        else
            std::copy(std::begin(spec.params[k].def), std::end(spec.params[k].def), values[k].begin());
    if (params.type != Json::Type::Object)
        return;
    for (const auto& [key, unused] : params.object) {
        bool known = false;
        for (const ParamSpec& p : spec.params)
            known = known || key == p.name;
        if (!known)
            errors.push_back({id, "unknown parameter '" + key + "'"});
    }
    for (size_t k = 0; k < spec.params.size(); ++k) {
        const ParamSpec& p = spec.params[k];
        const Json* v = params.get(p.name);
        if (!v)
            continue;
        const std::string bad = std::string("parameter '") + p.name + "' ";
        const bool isNumber = v->type == Json::Type::Number && std::isfinite(v->number);
        const auto outOfRange = [&](double x) { return x < p.min || x > p.max; };
        const auto range = [&] {
            return bad + "must be from " + fmtNum(p.min) + " to " + fmtNum(p.max);
        };
        switch (p.type) {
        case ParamType::Number:
            if (!isNumber)
                errors.push_back({id, bad + "must be a number"});
            else if (outOfRange(v->number))
                errors.push_back({id, range()});
            else
                values[k][0] = float(v->number);
            break;
        case ParamType::Int:
            if (!isNumber || v->number != std::floor(v->number))
                errors.push_back({id, bad + "must be a whole number"});
            else if (outOfRange(v->number))
                errors.push_back({id, range()});
            else
                values[k][0] = float(v->number);
            break;
        case ParamType::Bool:
            if (v->type != Json::Type::Bool)
                errors.push_back({id, bad + "must be true or false"});
            else
                values[k][0] = v->b ? 1.0f : 0.0f;
            break;
        case ParamType::Choice: {
            std::string text = v->type == Json::Type::String ? v->str : std::string();
            int index = -1, at = 0;
            const std::string choices = p.choices;
            size_t start = 0;
            while (start <= choices.size()) {
                size_t bar = choices.find('|', start);
                if (bar == std::string::npos)
                    bar = choices.size();
                if (choices.substr(start, bar - start) == text && index < 0)
                    index = at;
                ++at;
                start = bar + 1;
            }
            if (index < 0)
                errors.push_back({id, bad + "must be one of " + choices});
            else
                values[k][0] = float(index);
            break;
        }
        case ParamType::Color: {
            const bool ok = v->type == Json::Type::Array && (v->array.size() == 3 || v->array.size() == 4);
            bool numbers = ok;
            for (size_t c = 0; ok && c < v->array.size(); ++c)
                numbers = numbers && v->array[c].type == Json::Type::Number && std::isfinite(v->array[c].number);
            if (!numbers) {
                errors.push_back({id, bad + "must be [r, g, b] or [r, g, b, a]"});
                break;
            }
            values[k] = {0.0f, 0.0f, 0.0f, 1.0f};
            for (size_t c = 0; c < v->array.size(); ++c)
                values[k][c] = float(v->array[c].number);
            break;
        }
        case ParamType::Stops: {
            stops.clear();
            if (v->type != Json::Type::Array) {
                errors.push_back({id, bad + "must be a list of [position, r, g, b] stops"});
                break;
            }
            for (const Json& s : v->array) {
                bool good = s.type == Json::Type::Array && (s.array.size() == 4 || s.array.size() == 5);
                for (size_t c = 0; good && c < s.array.size(); ++c)
                    good = s.array[c].type == Json::Type::Number && std::isfinite(s.array[c].number);
                if (!good) {
                    errors.push_back({id, bad + "must be a list of [position, r, g, b] stops"});
                    break;
                }
                if (s.array[0].number < 0.0 || s.array[0].number > 1.0) {
                    errors.push_back({id, bad + "stop positions must be from 0 to 1"});
                    break;
                }
                std::array<float, 5> stop = {0.0f, 0.0f, 0.0f, 0.0f, 1.0f};
                for (size_t c = 0; c < s.array.size(); ++c)
                    stop[c] = float(s.array[c].number);
                stops.push_back(stop);
            }
            std::stable_sort(stops.begin(), stops.end(),
                             [](const std::array<float, 5>& a, const std::array<float, 5>& b) { return a[0] < b[0]; });
            break;
        }
        }
    }
}

// The doc node built from the file's JSON (what it says, with the shape checked).
MaterialGraphDoc docFromJson(const Json& j, Errors& errors);

void readMaterialJson(const Json& j, MaterialAsset& m, Errors& errors)
{
    const auto floats = [&](const char* key, float* out, size_t count) {
        if (const Json* v = j.get(key))
            for (size_t i = 0; i < count && i < v->array.size(); ++i)
                if (v->array[i].type == Json::Type::Number)
                    out[i] = float(v->array[i].number);
    };
    floats("baseColor", m.baseColor, 4);
    floats("emissive", m.emissive, 3);
    floats("size", m.size, 2);
    m.metallic = float(j.getNumber("metallic", m.metallic));
    m.roughness = float(j.getNumber("roughness", m.roughness));
    m.emissiveStrength = float(j.getNumber("emissiveStrength", m.emissiveStrength));
    m.normalScale = float(j.getNumber("normalScale", m.normalScale));
    m.occlusionStrength = float(j.getNumber("occlusionStrength", m.occlusionStrength));
    m.alphaCutoff = float(j.getNumber("alphaCutoff", m.alphaCutoff));
    m.doubleSided = j.getBool("doubleSided", m.doubleSided);
    m.parallax = float(std::max(0.0, j.getNumber("parallax", 0.0)));
    m.size[0] = std::max(m.size[0], 0.0f), m.size[1] = std::max(m.size[1], 0.0f);
    m.alpha = j.getString("alpha", "opaque");
    if (m.alpha != "opaque" && m.alpha != "mask" && m.alpha != "blend") {
        errors.push_back({"", "material alpha must be opaque, mask or blend"});
        m.alpha = "opaque";
    }
}

MaterialGraphDoc docFromJson(const Json& j, Errors& errors)
{
    MaterialGraphDoc d;
    if (j.type != Json::Type::Object) {
        errors.push_back({"", "a .fmatgraph is a JSON object"});
        return d;
    }
    const Json* format = j.get("format");
    if (!format || format->type != Json::Type::Number || format->number != 1.0)
        errors.push_back({"", "format must be 1"});
    d.name = j.getString("name");
    if (const Json* s = j.get("size")) {
        if (s->type != Json::Type::Number || s->number != std::floor(s->number) || s->number < 8 || s->number > 4096)
            errors.push_back({"", "size must be a whole number from 8 to 4096"});
        else
            d.size = int(s->number);
    }
    if (const Json* s = j.get("seed")) {
        if (s->type != Json::Type::Number || s->number != std::floor(s->number) || s->number < 0 ||
            s->number > 4294967295.0)
            errors.push_back({"", "seed must be a whole number from 0 to 4294967295"});
        else
            d.seed = uint32_t(s->number);
    }
    if (const Json* nodes = j.get("nodes")) {
        if (nodes->type != Json::Type::Array)
            errors.push_back({"", "nodes must be a list"});
        else for (const Json& item : nodes->array) {
            if (item.type != Json::Type::Object) {
                errors.push_back({"", "a node must be an object"});
                continue;
            }
            MaterialGraphNode node;
            node.id = item.getString("id");
            node.type = item.getString("type");
            if (node.id.empty()) {
                errors.push_back({"", "a node has no id"});
                continue;
            }
            if (const Json* at = item.get("at"))
                if (at->type == Json::Type::Array && at->array.size() >= 2 && at->array[0].type == Json::Type::Number &&
                    at->array[1].type == Json::Type::Number) {
                    node.at[0] = float(at->array[0].number);
                    node.at[1] = float(at->array[1].number);
                }
            if (const Json* p = item.get("params")) {
                if (p->type == Json::Type::Object)
                    node.params = *p;
                else if (p->type != Json::Type::Null)
                    errors.push_back({node.id, "params must be an object"});
            }
            d.nodes.push_back(std::move(node));
        }
    }
    if (const Json* links = j.get("links")) {
        if (links->type != Json::Type::Array)
            errors.push_back({"", "links must be a list"});
        else for (const Json& item : links->array) {
            if (item.type != Json::Type::Object) {
                errors.push_back({"", "a link must be an object"});
                continue;
            }
            d.links.push_back({item.getString("from"), item.getString("out"), item.getString("to"), item.getString("in")});
        }
    }
    if (const Json* m = j.get("material")) {
        if (m->type == Json::Type::Object)
            readMaterialJson(*m, d.material, errors);
        else
            errors.push_back({"", "material must be an object"});
    }
    return d;
}

// Checks the document and fills the plan (when there are no errors).
void compileInto(MaterialGraphResult& r)
{
    const MaterialGraphDoc& doc = r.doc;
    Errors& errors = r.errors;

    struct Parsed {
        std::string id;
        const NodeSpec* spec = nullptr;
        std::vector<std::array<float, 4>> values;
        std::vector<std::array<float, 5>> stops;
        std::vector<int> src, srcPort;  // (by input port: the Parsed index, the output port)
    };
    std::vector<Parsed> parsed;
    std::map<std::string, int> byId;

    for (size_t d = 0; d < doc.nodes.size(); ++d) {
        const MaterialGraphNode& dn = doc.nodes[d];
        if (byId.count(dn.id)) {
            errors.push_back({dn.id, "duplicate node id"});
            continue;
        }
        const NodeSpec* spec = findNodeSpec(dn.type);
        if (!spec) {
            errors.push_back({dn.id, "unknown node type '" + dn.type + "'"});
            continue;
        }
        if (std::strcmp(spec->type, "output") == 0 && std::any_of(parsed.begin(), parsed.end(), [](const Parsed& p) {
                return std::strcmp(p.spec->type, "output") == 0;
            })) {
            errors.push_back({dn.id, "a second output node: a graph has one"});
            continue;
        }
        Parsed p;
        p.id = dn.id;
        p.spec = spec;
        readParams(*spec, dn.params, dn.id, p.values, p.stops, errors);
        p.src.assign(spec->inputs.size(), -1);
        p.srcPort.assign(spec->inputs.size(), 0);
        byId[dn.id] = int(parsed.size());
        parsed.push_back(std::move(p));
    }

    for (const MaterialGraphLink& link : doc.links) {
        const auto to = byId.find(link.to), from = byId.find(link.from);
        if (to == byId.end()) {
            if (from == byId.end())
                errors.push_back({"", "link from '" + link.from + "' to '" + link.to + "': no such nodes"});
            else
                errors.push_back({link.from, "link to '" + link.to + "': no such node"});
            continue;
        }
        Parsed& dst = parsed[size_t(to->second)];
        if (from == byId.end()) {
            errors.push_back({dst.id, "link from '" + link.from + "': no such node"});
            continue;
        }
        const Parsed& src = parsed[size_t(from->second)];
        int inPort = -1, outPort = -1;
        for (size_t k = 0; k < dst.spec->inputs.size(); ++k)
            if (link.in == dst.spec->inputs[k].name)
                inPort = int(k);
        for (size_t k = 0; k < src.spec->outputs.size(); ++k)
            if (link.out == src.spec->outputs[k].name)
                outPort = int(k);
        if (inPort < 0) {
            errors.push_back({dst.id, "no input '" + link.in + "' on " + dst.spec->type});
            continue;
        }
        if (outPort < 0) {
            errors.push_back({dst.id, "no output '" + link.out + "' on " + src.spec->type + " '" + src.id + "'"});
            continue;
        }
        if (dst.src[size_t(inPort)] >= 0) {
            errors.push_back({dst.id, "input '" + link.in + "' is linked twice"});
            continue;
        }
        dst.src[size_t(inPort)] = from->second;
        dst.srcPort[size_t(inPort)] = outPort;
    }

    for (const Parsed& p : parsed)
        for (size_t k = 0; k < p.spec->inputs.size(); ++k)
            if (p.spec->inputs[k].required && p.src[k] < 0)
                errors.push_back({p.id, std::string("input '") + p.spec->inputs[k].name + "' is not linked"});

    // Evaluation order (Kahn's, in file order); what is left is in a cycle or downstream of one.
    const size_t count = parsed.size();
    std::vector<int> pending(count, 0);
    std::vector<std::vector<int>> users(count);
    for (size_t v = 0; v < count; ++v)
        for (const int s : parsed[v].src)
            if (s >= 0) {
                ++pending[v];
                users[size_t(s)].push_back(int(v));
            }
    std::vector<int> order;
    std::vector<bool> done(count, false);
    for (size_t v = 0; v < count; ++v)
        if (pending[v] == 0)
            order.push_back(int(v));
    for (size_t head = 0; head < order.size(); ++head) {
        done[size_t(order[head])] = true;
        for (const int u : users[size_t(order[head])])
            if (--pending[size_t(u)] == 0)
                order.push_back(u);
    }
    for (size_t v = 0; v < count; ++v) {
        if (done[v])
            continue;
        // In a cycle when it can reach itself through users.
        std::vector<bool> seen(count, false);
        std::vector<int> stack(users[v].begin(), users[v].end());
        bool cyclic = false;
        while (!stack.empty() && !cyclic) {
            const int u = stack.back();
            stack.pop_back();
            if (u == int(v)) {
                cyclic = true;
                break;
            }
            if (seen[size_t(u)])
                continue;
            seen[size_t(u)] = true;
            for (const int w : users[size_t(u)])
                stack.push_back(w);
        }
        if (cyclic)
            errors.push_back({parsed[v].id, "is part of a cycle: its output feeds back into its own inputs"});
    }

    if (!errors.empty())
        return;

    auto plan = std::make_shared<CompiledMaterialGraph>();
    std::vector<int> planIndex(count, -1);
    for (size_t k = 0; k < order.size(); ++k)
        planIndex[size_t(order[k])] = int(k);
    for (const int v : order) {
        const Parsed& p = parsed[size_t(v)];
        CNode n;
        n.id = p.id;
        n.spec = p.spec;
        n.op = Op(p.spec - kNodes);
        n.values = p.values;
        n.stops = p.stops;
        for (const int s : p.src)
            n.src.push_back(s >= 0 ? planIndex[size_t(s)] : -1);
        n.srcPort = p.srcPort;
        if (n.op == Op::Output)
            plan->output = int(plan->nodes.size());
        plan->nodes.push_back(std::move(n));
    }
    r.plan = plan;
}

// ---- The evaluation driver.

struct Target {
    int node = 0;  // plan index
    int port = 0;
};

// Runs the nodes the targets need, in order; each node's images are freed after their last use.
std::vector<Image> runTargets(const CompiledMaterialGraph& plan, const std::vector<Target>& targets, const Env& env)
{
    const size_t count = plan.nodes.size();
    std::vector<bool> needed(count, false);
    std::vector<int> stack;
    for (const Target& t : targets)
        if (!needed[size_t(t.node)]) {
            needed[size_t(t.node)] = true;
            stack.push_back(t.node);
        }
    while (!stack.empty()) {
        const int v = stack.back();
        stack.pop_back();
        for (const int s : plan.nodes[size_t(v)].src)
            if (s >= 0 && !needed[size_t(s)]) {
                needed[size_t(s)] = true;
                stack.push_back(s);
            }
    }
    std::vector<int> uses(count, 0);
    for (size_t v = 0; v < count; ++v)
        if (needed[v])
            for (const int s : plan.nodes[v].src)
                if (s >= 0)
                    ++uses[size_t(s)];
    for (const Target& t : targets)
        ++uses[size_t(t.node)];  // (kept until the end)

    std::vector<std::vector<Image>> results(count);
    for (size_t v = 0; v < count; ++v) {
        if (!needed[v])
            continue;
        const CNode& n = plan.nodes[v];
        std::vector<const Image*> in(n.src.size(), nullptr);
        for (size_t p = 0; p < n.src.size(); ++p)
            if (n.src[p] >= 0)
                in[p] = &results[size_t(n.src[p])][size_t(n.srcPort[p])];
        results[v] = evalNode(n, in, env);
        for (const int s : n.src)
            if (s >= 0 && --uses[size_t(s)] == 0)
                results[size_t(s)] = {};
    }

    std::vector<Image> out(targets.size());
    for (size_t j = 0; j < targets.size(); ++j)
        out[j] = results[size_t(targets[j].node)][size_t(targets[j].port)];
    return out;
}

bool makeEnv(const MaterialGraphResult& g, const EvalSettings& s, Env& env, std::string& error)
{
    if (!g.ok()) {
        error = "the graph has errors";
        return false;
    }
    env.size = s.size ? s.size : g.doc.size;
    if (env.size < 8 || env.size > 4096) {
        error = "size must be from 8 to 4096";
        return false;
    }
    env.seed = s.seed ? *s.seed : g.doc.seed;
    env.serial = s.serial;
    dmath::setupFloatingPoint();
    return true;
}

Image constantMap(MapSlot slot, const MaterialAsset& m)
{
    switch (slot) {
    case MapSlot::BaseColor: {
        Image im = makeImage(1, 4);
        std::copy(std::begin(m.baseColor), std::end(m.baseColor), im.px.begin());
        return im;
    }
    case MapSlot::Normal: {
        Image im = makeImage(1, 4);
        im.px = {0.5f, 0.5f, 1.0f, 1.0f};
        return im;
    }
    case MapSlot::Metallic: {
        Image im = makeImage(1, 1);
        im.px[0] = m.metallic;
        return im;
    }
    case MapSlot::Roughness: {
        Image im = makeImage(1, 1);
        im.px[0] = m.roughness;
        return im;
    }
    case MapSlot::Occlusion: {
        Image im = makeImage(1, 1);
        im.px[0] = 1.0f;
        return im;
    }
    case MapSlot::Height: {
        Image im = makeImage(1, 1);
        im.px[0] = 0.5f;
        return im;
    }
    case MapSlot::Emissive: {
        Image im = makeImage(1, 4);
        im.px = {m.emissive[0], m.emissive[1], m.emissive[2], 1.0f};
        return im;
    }
    default: return {};
    }
}

// The constant of a map of size 1 stretched to `size` (the render path's unconnected maps).
Image fillTo(const Image& one, int size)
{
    Image out = makeImage(size, one.channels);
    for (size_t i = 0; i < size_t(size) * size; ++i)
        std::copy(one.px.begin(), one.px.end(), out.px.begin() + long(i * one.channels));
    return out;
}

float sRgbOf(float v)
{
    v = clamp01(v);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
}

// The file's path for a texture: relative to the project (a project.falcon above the folder), else
// to the folder.
std::string texturePath(const std::filesystem::path& file, const std::filesystem::path& folder)
{
    std::error_code ec;
    for (std::filesystem::path root = folder; !root.empty();) {
        if (std::filesystem::exists(root / "project.falcon", ec)) {
            const std::filesystem::path rel = file.lexically_relative(root);
            if (!rel.empty() && *rel.begin() != "..")
                return rel.generic_string();
            break;
        }
        const std::filesystem::path parent = root.parent_path();
        if (parent == root)
            break;
        root = parent;
    }
    return file.filename().generic_string();
}

}  // namespace

// ---- Public: the library, the document, the compile.

std::span<const NodeSpec> nodeLibrary() { return kNodes; }

const NodeSpec* findNodeSpec(std::string_view type)
{
    for (const NodeSpec& spec : kNodes)
        if (type == spec.type)
            return &spec;
    return nullptr;
}

const char* mapSlotName(MapSlot slot)
{
    static constexpr const char* kNames[] = {"baseColor", "normal", "metallic", "roughness", "occlusion", "height", "emissive"};
    return kNames[size_t(slot)];
}

MapEncoding mapEncoding(MapSlot slot)
{
    return slot == MapSlot::BaseColor || slot == MapSlot::Emissive ? MapEncoding::Srgb : MapEncoding::Linear;
}

float Image::value(int x, int y) const { return px[(size_t(y) * size + x) * channels]; }

namespace {

Json numberArray(std::initializer_list<double> values)
{
    Json arr;
    arr.type = Json::Type::Array;
    for (const double v : values)
        arr.array.push_back(Json::makeNumber(v));
    return arr;
}

}  // namespace

std::string writeMaterialGraph(const MaterialGraphDoc& doc)
{
    Json root = Json::makeObject();
    root.set("format", Json::makeNumber(1));
    root.set("name", Json::makeString(doc.name));
    root.set("size", Json::makeNumber(doc.size));
    root.set("seed", Json::makeNumber(double(doc.seed)));
    Json nodes;
    nodes.type = Json::Type::Array;
    for (const MaterialGraphNode& n : doc.nodes) {
        Json o = Json::makeObject();
        o.set("id", Json::makeString(n.id));
        o.set("type", Json::makeString(n.type));
        o.set("at", numberArray({n.at[0], n.at[1]}));
        if (n.params.type == Json::Type::Object && !n.params.object.empty())
            o.set("params", n.params);
        nodes.array.push_back(std::move(o));
    }
    root.set("nodes", nodes);
    Json links;
    links.type = Json::Type::Array;
    for (const MaterialGraphLink& l : doc.links) {
        Json o = Json::makeObject();
        o.set("from", Json::makeString(l.from));
        o.set("out", Json::makeString(l.out));
        o.set("to", Json::makeString(l.to));
        o.set("in", Json::makeString(l.in));
        links.array.push_back(std::move(o));
    }
    root.set("links", links);
    const MaterialAsset& m = doc.material;
    Json mat = Json::makeObject();
    mat.set("name", Json::makeString(m.name));
    mat.set("baseColor", numberArray({m.baseColor[0], m.baseColor[1], m.baseColor[2], m.baseColor[3]}));
    mat.set("metallic", Json::makeNumber(m.metallic));
    mat.set("roughness", Json::makeNumber(m.roughness));
    mat.set("emissive", numberArray({m.emissive[0], m.emissive[1], m.emissive[2]}));
    mat.set("emissiveStrength", Json::makeNumber(m.emissiveStrength));
    mat.set("normalScale", Json::makeNumber(m.normalScale));
    mat.set("occlusionStrength", Json::makeNumber(m.occlusionStrength));
    mat.set("alpha", Json::makeString(m.alpha));
    mat.set("alphaCutoff", Json::makeNumber(m.alphaCutoff));
    mat.set("doubleSided", Json::makeBool(m.doubleSided));
    mat.set("size", numberArray({m.size[0], m.size[1]}));
    mat.set("parallax", Json::makeNumber(m.parallax));
    root.set("material", mat);
    return root.dump(2) + "\n";
}

MaterialGraphResult compileMaterialGraph(std::string_view text)
{
    MaterialGraphResult r;
    Json j;
    try {
        j = Json::parse(text);
    } catch (const std::exception& e) {
        r.errors.push_back({"", std::string("not valid JSON: ") + e.what()});
        return r;
    }
    r.doc = docFromJson(j, r.errors);
    compileInto(r);
    return r;
}

MaterialGraphResult compileMaterialGraph(const MaterialGraphDoc& doc)
{
    MaterialGraphResult r;
    r.doc = doc;
    compileInto(r);
    return r;
}

// ---- Public: evaluation.

bool evaluateMaterialGraph(const MaterialGraphResult& graph, const EvalSettings& settings, MaterialMaps& out,
                           std::string& error, uint32_t slotMask)
{
    Env env;
    if (!makeEnv(graph, settings, env, error))
        return false;
    const CompiledMaterialGraph& plan = *graph.plan;
    if (plan.output < 0) {
        error = "the graph has no output node";
        return false;
    }
    const CNode& output = plan.nodes[size_t(plan.output)];
    out = {};
    out.size = env.size;
    std::vector<Target> targets;
    std::vector<int> targetSlot;
    for (size_t slot = 0; slot < size_t(MapSlot::Count); ++slot) {
        if (!(slotMask & (1u << slot)))
            continue;
        const int src = output.src[slot];
        out.connected[slot] = src >= 0;
        if (src >= 0) {
            targets.push_back({src, output.srcPort[slot]});
            targetSlot.push_back(int(slot));
        }
    }
    const std::vector<Image> images = targets.empty() ? std::vector<Image>{} : runTargets(plan, targets, env);
    for (size_t j = 0; j < images.size(); ++j) {
        const size_t slot = size_t(targetSlot[j]);
        out.maps[slot] = toChannels(images[j], kSlotChannels[slot]);
    }
    for (size_t slot = 0; slot < size_t(MapSlot::Count); ++slot)
        if ((slotMask & (1u << slot)) && !out.connected[slot])
            out.maps[slot] = fillTo(constantMap(MapSlot(slot), graph.doc.material), env.size);
    return true;
}

bool evaluateNodeOutput(const MaterialGraphResult& graph, std::string_view nodeId, std::string_view port,
                        const EvalSettings& settings, Image& out, std::string& error)
{
    Env env;
    if (!makeEnv(graph, settings, env, error))
        return false;
    const CompiledMaterialGraph& plan = *graph.plan;
    for (size_t v = 0; v < plan.nodes.size(); ++v) {
        const CNode& n = plan.nodes[v];
        if (n.id != nodeId)
            continue;
        if (n.spec->outputs.empty()) {
            error = "node '" + n.id + "' has no outputs";
            return false;
        }
        size_t p = 0;
        if (!port.empty()) {
            bool found = false;
            for (size_t k = 0; k < n.spec->outputs.size(); ++k)
                if (port == n.spec->outputs[k].name) {
                    p = k;
                    found = true;
                }
            if (!found) {
                error = "node '" + n.id + "' has no output '" + std::string(port) + "'";
                return false;
            }
        }
        out = runTargets(plan, {Target{int(v), int(p)}}, env).front();
        return true;
    }
    error = "no node '" + std::string(nodeId) + "'";
    return false;
}

// ---- Public: images and export.

bool writeImagePng(const Image& image, MapEncoding encoding, const std::string& path, std::string& error)
{
    if (image.size <= 0 || (image.channels != 1 && image.channels != 4)) {
        error = "no image to write";
        return false;
    }
    const size_t count = size_t(image.size) * image.size;
    std::vector<uint8_t> bytes(count * 4);
    const auto byte = [&](float v) {
        return uint8_t(clamp01(v) * 255.0f + 0.5f);
    };
    for (size_t i = 0; i < count; ++i) {
        float rgba[4];
        rgbaOf(image, i, rgba);
        for (int k = 0; k < 3; ++k) {
            const float v = encoding == MapEncoding::Srgb ? sRgbOf(rgba[k]) : rgba[k];
            bytes[i * 4 + k] = byte(v);
        }
        bytes[i * 4 + 3] = byte(rgba[3]);
    }
    SDL_Surface* surface = SDL_CreateSurfaceFrom(image.size, image.size, SDL_PIXELFORMAT_RGBA32, bytes.data(), image.size * 4);
    const bool ok = surface && SDL_SavePNG(surface, path.c_str());
    if (!ok)
        error = "cannot write " + path + ": " + SDL_GetError();
    SDL_DestroySurface(surface);
    return ok;
}

bool exportMaterialGraph(const MaterialGraphResult& graph, const std::string& outDir, const std::string& baseName,
                         const EvalSettings& settings, std::vector<std::string>* written, std::string& error)
{
    MaterialMaps maps;
    if (!evaluateMaterialGraph(graph, settings, maps, error))
        return false;
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    if (ec) {
        error = "cannot create " + outDir + " (" + ec.message() + ")";
        return false;
    }
    const std::filesystem::path folder = std::filesystem::absolute(outDir, ec);
    MaterialAsset m = graph.doc.material;
    m.name = graph.doc.name.empty() ? baseName : graph.doc.name;
    for (int s = 0; s < 4; ++s)
        m.textures[s].clear();
    m.height.clear();

    const auto file = [&](const std::string& suffix) { return folder / (baseName + suffix); };
    const auto save = [&](const std::filesystem::path& path, const Image& image, MapEncoding enc) {
        if (!writeImagePng(image, enc, path.string(), error))
            return false;
        if (written)
            written->push_back(path.string());
        return true;
    };

    // Colour and normal: the slots as they are; metallicRoughness: G roughness, B metallic (an
    // unconnected one is 1, so the material's factor is all of it); occlusion and height: their own.
    const auto connected = [&](MapSlot s) { return maps.connected[size_t(s)]; };
    if (connected(MapSlot::BaseColor)) {
        const std::filesystem::path p = file("_baseColor.png");
        if (!save(p, maps.maps[size_t(MapSlot::BaseColor)], MapEncoding::Srgb))
            return false;
        m.textures[0] = texturePath(p, folder);
    }
    if (connected(MapSlot::Normal)) {
        const std::filesystem::path p = file("_normal.png");
        if (!save(p, maps.maps[size_t(MapSlot::Normal)], MapEncoding::Linear))
            return false;
        m.textures[1] = texturePath(p, folder);
    }
    if (connected(MapSlot::Metallic) || connected(MapSlot::Roughness)) {
        Image packed = makeImage(maps.size, 4);
        const Image& rough = maps.maps[size_t(MapSlot::Roughness)];
        const Image& metal = maps.maps[size_t(MapSlot::Metallic)];
        for (size_t i = 0; i < size_t(maps.size) * maps.size; ++i) {
            packed.px[i * 4] = 1.0f;
            packed.px[i * 4 + 1] = connected(MapSlot::Roughness) ? rough.px[i] : 1.0f;
            packed.px[i * 4 + 2] = connected(MapSlot::Metallic) ? metal.px[i] : 1.0f;
            packed.px[i * 4 + 3] = 1.0f;
        }
        const std::filesystem::path p = file("_metallicRoughness.png");
        if (!save(p, packed, MapEncoding::Linear))
            return false;
        m.textures[2] = texturePath(p, folder);
    }
    if (connected(MapSlot::Occlusion)) {
        const std::filesystem::path p = file("_occlusion.png");
        if (!save(p, maps.maps[size_t(MapSlot::Occlusion)], MapEncoding::Linear))
            return false;
        m.textures[3] = texturePath(p, folder);
    }
    if (connected(MapSlot::Height)) {
        const std::filesystem::path p = file("_height.png");
        if (!save(p, maps.maps[size_t(MapSlot::Height)], MapEncoding::Linear))
            return false;
        m.height = texturePath(p, folder);
    }
    if (connected(MapSlot::Emissive)) {
        // (a .fmat has no emissive texture slot yet: the map is written, not referenced)
        if (!save(file("_emissive.png"), maps.maps[size_t(MapSlot::Emissive)], MapEncoding::Srgb))
            return false;
    }

    const std::filesystem::path fmat = folder / (baseName + ".fmat");
    if (!writeMaterialAsset(fmat.string(), m, error))
        return false;
    if (written)
        written->push_back(fmat.string());
    return true;
}

}  // namespace fx::matgraph
