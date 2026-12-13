#pragma once

// An endless world's ground, made where it is asked for (a pure function of world position: any
// part, at any time, on any thread, comes out the same).
//
// Large fields vary slowly over the world: a continent field (land and ocean, coasts), a
// temperature and a moisture field (what grows), and a mountain field (where ranges rise). They
// are evaluated on a world-aligned lattice (every 8 m) and interpolated between, so a sample
// costs little more than its own detail. Temperature and moisture pick the biome (meadow,
// forest, desert, badlands, tundra, wetland) with soft edges between them; each biome has its
// own shape of ground and its own paint, mountains rise over any of them, and coasts slope into
// the sea. The ground around the origin is a gentle meadow, a place to start.
//
// Painting reads the slope, from the ground one step around each sample (at the step asked
// for: the coarse map's far paint is as coarse as its samples).

#include "terrain/terrain.h"

#include <cstdint>
#include <memory>
#include <string>

namespace fx {

struct Json;

enum class Biome : uint8_t { Ocean, Beach, Meadow, Forest, Desert, Badlands, Tundra, Wetland, Mountains, Count };
extern const char* const kBiomeNames[uint32_t(Biome::Count)];

struct WorldGenSettings {
    uint32_t seed = 1;
    float seaLevel = 0.0f;   // world height of the sea
    float startRadius = 900.0f;  // metres around the origin kept a gentle meadow
    // How wide the world's large features are (coasts, climates, where ranges rise): 1 as made,
    // less for a world whose biomes come closer together (a game on foot: 0.35 or so).
    float scale = 1.0f;
    // A level clearing round the origin (a game's start): this many metres exactly flat (0: none),
    // easing into the ground around it over as many again, painted dry grass and dirt.
    float flatRadius = 0.0f;
    std::string scatter;  // the scatter layers (JSON), if not the world's own rocks
    std::string layers;   // the paint layers' looks (JSON, in Layer's order), if not the generated ones
};

// What the world is at a point (game logic: what to put where).
struct WorldPoint {
    float height = 0.0f;       // ground, world metres
    float temperature = 0.5f;  // 0 cold .. 1 hot
    float moisture = 0.5f;     // 0 dry .. 1 wet
    float land = 1.0f;         // 0 sea .. 1 land
    float mountains = 0.0f;    // 0 .. 1
    Biome biome = Biome::Meadow;
};

class WorldGenerator final : public TerrainSource {
public:
    explicit WorldGenerator(const WorldGenSettings& settings);

    void fill(int64_t x0, int64_t z0, uint32_t step, uint32_t w, uint32_t h, float spacing, float* heights,
              uint32_t* materials) const override;
    float detail() const override { return 3.0f; }
    std::string layersJson() const override;
    std::string scatterJson() const override;  // rocks (the built-in meshes of falcon cook --rocks)

    WorldPoint at(double x, double z) const;
    // The level clearing's height (flatRadius > 0): the ground at the origin, at least 4 m above the sea.
    float flatHeight() const { return flatHeight_; }
    // A map: `w` x `h` RGBA pixels (rows from north, -z, down) centred on (cx, cz), `metres` a
    // pixel; biomes coloured, the sea by its depth, the ground shaded by its slopes.
    void map(double cx, double cz, double metres, uint32_t w, uint32_t h, uint8_t* rgba) const;
    const WorldGenSettings& settings() const { return s_; }

    // The paint layers, in order (layersJson()).
    enum Layer : uint32_t { Grass, DryGrass, ForestFloor, Dirt, Rock, RedRock, Sand, Snow, Mud, Seabed, LayerCount };

private:
    struct Climate {
        float continent, temperature, moisture, mountains, start;
    };
    Climate climateAt(double x, double z) const;   // the large fields at a point (exact)
    float groundAt(double x, double z, const Climate& c, float* biomeWeights) const;

    WorldGenSettings s_;
    float flatHeight_ = 0.0f;
};

// A world generator from an endless terrain's JSON ({"source": "world", "seed": ...}).
std::shared_ptr<WorldGenerator> makeWorldGenerator(const Json& j);

}  // namespace fx
