#pragma once

// Heightfield terrain data: a square grid of tiles of 16-bit heights and material maps (which
// layers show where, and holes), streamed from <scene>.terrain/ around a focus point, plus what
// the renderer needs to pick patch levels.
//
// Samples: (tiles * 256 + 1)^2 on a regular grid, `spacing` apart, height = heightMin +
// value / 65535 * (heightMax - heightMin). Tile (tx, tz) holds samples [256 tx, 256 tx + 256] on
// each axis, so neighbouring tiles share their edge samples (writes update every copy).
//
// Patches (what the renderer draws): a node of level L is 8 x 8 quads of 2^L samples each, its
// 9 x 9 vertices taken from the grid every 2^L samples. Level 0 is full detail; levels 0..5 lie
// inside one tile (level 5 = the whole tile); the root covers the terrain. Every node knows its
// height bounds and its error: the largest height difference between its surface and full detail.
// Levels below kCoarseLevel need their tile resident; coarser levels read the coarse map (every
// 8th sample of the grid, always resident) and their nodes are always known.
//
// Endless terrains (openEndless, or "endless" in terrain.json): the grid is a window of
// `tiles` x `tiles` over unbounded tile coordinates, its tiles made by a TerrainSource (or read
// back from the edits written when an edited tile left the window). When the focus nears an
// edge the window slides by whole tiles (slide): the origin moves, tiles still inside keep their
// data, the coarse map's new part comes from the source, and the change log restarts (every
// consumer redoes everything, as after a load). Positions stay world metres.

#include "core/math.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <span>
#include <vector>

namespace fx {

namespace terrain {
inline constexpr uint32_t kTileQuads = 256;
inline constexpr uint32_t kTileSamples = kTileQuads + 1;
inline constexpr uint32_t kTileSampleCount = kTileSamples * kTileSamples;
inline constexpr uint32_t kPatchQuads = 8;
inline constexpr uint32_t kPatchSamples = kPatchQuads + 1;
inline constexpr uint32_t kTileLevels = 6;   // levels 0..5 fit in one tile
inline constexpr uint32_t kCoarseLevel = 3;  // this level and coarser sample the coarse map
inline constexpr uint32_t kCoarseStep = 1u << kCoarseLevel;
inline constexpr uint32_t kMaxTiles = 64;    // per side: 16384 quads (8 km at 0.5 m)
inline constexpr uint32_t kMaxLayers = 32;   // material layers

// Material map, one uint32 per sample: two layer ids, how much of the second shows (0..255),
// and flags. kHole on a sample cuts out the grid cell it is the minimum corner of; kScatterMask
// << n marks it in scatter layer n's painted mask (n < 7).
inline constexpr uint32_t kHole = 1u << 24;
inline constexpr uint32_t kScatterMask = 1u << 25;
inline uint32_t packMaterial(uint32_t a, uint32_t b, uint32_t weightB, uint32_t flags = 0)
{
    return (a & 0xff) | (b & 0xff) << 8 | (weightB & 0xff) << 16 | flags;
}
inline uint32_t materialA(uint32_t m) { return m & 0xff; }
inline uint32_t materialB(uint32_t m) { return (m >> 8) & 0xff; }
inline uint32_t materialWeightB(uint32_t m) { return (m >> 16) & 0xff; }

// What a change touched (TerrainChange::kinds).
inline constexpr uint32_t kChangeHeights = 1, kChangeMaterials = 2, kChangeHoles = 4;
}  // namespace terrain

// Where an endless terrain's ground comes from: heights (world metres) and materials for samples
// (x0 + i * step, z0 + j * step), i < w, j < h, in world sample coordinates (sample (0, 0) at
// world (0, 0), `spacing` apart). Called from several loader threads and the main thread at once:
// a pure function of the sample's position, the same every call.
class TerrainSource {
public:
    virtual ~TerrainSource() = default;
    virtual void fill(int64_t x0, int64_t z0, uint32_t step, uint32_t w, uint32_t h, float spacing, float* heights,
                      uint32_t* materials) const = 0;
    // How far the full-detail surface may stray from the surface through every 8th sample
    // (metres): the far patches' error and height bounds before their tile is made.
    virtual float detail() const { return 2.0f; }
    // The material layers its paint refers to (a terrain.json "layers" array; "": none of its own).
    virtual std::string layersJson() const { return {}; }
    // Its scatter layers (a terrain.json "scatter" array; "": none of its own).
    virtual std::string scatterJson() const { return {}; }
};

struct TerrainSettings {
    float originX = 0.0f, originZ = 0.0f;  // world position of sample (0, 0), the terrain's min corner
    uint32_t tiles = 4;                     // per side, a power of two up to terrain::kMaxTiles
    float spacing = 0.5f;                   // between samples, metres
    float heightMin = -200.0f, heightMax = 800.0f;  // range of the 16-bit heights
};

struct TerrainNode {
    float error;   // largest difference between this node's surface and full detail (m)
    float lo, hi;  // height bounds of the full-detail surface under it (world)
};

// A rectangle of global sample coordinates, inclusive.
struct TerrainRect {
    int32_t x0, z0, x1, z1;
    bool empty() const { return x1 < x0 || z1 < z0; }
};

struct TerrainChange {
    TerrainRect rect;
    uint32_t kinds;  // terrain::kChange*
};

// One tile's raw data (undo snapshots, GPU uploads).
struct TerrainTileData {
    std::vector<uint16_t> heights;    // kTileSamples^2
    std::vector<uint32_t> materials;  // kTileSamples^2
};

class Terrain {
public:
    Terrain() = default;
    Terrain(const Terrain&) = delete;
    Terrain& operator=(const Terrain&) = delete;
    ~Terrain();

    // A new terrain at `height` (world), with rolling hills `hills` metres high when > 0. Every
    // tile is resident and unsaved.
    bool create(const TerrainSettings& settings, float height, float hills, uint32_t seed);
    // An endless terrain: a window of `settings.tiles` per side round (centerX, centerZ), its tiles
    // made by `source` as stream() wants them. Edited tiles leaving the window, and save(), write
    // their data to `editsDir` (none: they stay resident), from which they are read back first.
    // `endlessJson`: what terrain.json keeps under "endless" (written back by save()).
    bool openEndless(const TerrainSettings& settings, std::shared_ptr<const TerrainSource> source, float centerX, float centerZ,
                     std::string editsDir, std::string endlessJson = "{}");
    bool endless() const { return source_ != nullptr; }
    const TerrainSource* source() const { return source_.get(); }
    // The world tile of the window's tile (0, 0) (0, 0 for a terrain of files).
    int64_t windowTileX() const { return windowX_; }
    int64_t windowTileZ() const { return windowZ_; }
    // Bumped when the window slides (and at a load): every sample, tile and node may have moved.
    uint64_t layoutRevision() const { return layoutRevision_; }
    // Slides an endless window so `focus` is well inside it (stream() does it). True when it slid.
    bool slide(float3 focus);
    // An endless window's check (tests): the resident tiles and the coarse map against what the
    // source makes where they now are (edited tiles left out). Returns the samples that differ.
    uint64_t checkEndless(uint64_t* checked = nullptr) const;
    const std::string& editsDir() const { return editsDir_; }
    void setEditsDir(std::string dir) { editsDir_ = std::move(dir); }
    const std::string& endlessJson() const { return endlessJson_; }
    // <scene>.terrain/: settings and the coarse map now, tiles streamed by stream().
    bool load(const std::string& dir);
    // Writes the unsaved tiles (their region files), the coarse map and the settings.
    bool save(const std::string& dir);
    void unload();
    static std::string dirFor(const std::string& scenePath);

    bool valid() const { return !tiles_.empty(); }
    bool dirty() const { return dirtyTiles_ > 0 || settingsDirty_; }
    const TerrainSettings& settings() const { return settings_; }
    uint32_t tilesPerSide() const { return settings_.tiles; }
    uint32_t samplesPerSide() const { return settings_.tiles * terrain::kTileQuads + 1; }
    uint32_t levels() const { return levels_; }  // patch levels 0..levels() - 1
    float worldSize() const { return float(settings_.tiles * terrain::kTileQuads) * settings_.spacing; }
    // World AABB: the terrain's extent and its height bounds.
    void bounds(float lo[3], float hi[3]) const;

    float toWorld(uint16_t v) const { return settings_.heightMin + float(v) * heightScale_; }
    uint16_t fromWorld(float h) const;
    float3 samplePosition(int32_t gx, int32_t gz) const;

    // Samples: full detail where the tile is resident, the coarse map's (bilinear) otherwise.
    bool tileResident(uint32_t tx, uint32_t tz) const;
    uint16_t sample(int32_t gx, int32_t gz) const;  // clamped to the grid
    float heightAt(float x, float z) const;         // world, bilinear on the triangles' grid
    // Nearest hit of a ray with the surface (t along `dir`, which needs not be unit).
    bool raycast(float3 origin, float3 dir, float maxT, float& t) const;

    // Nodes. node() of a level below kCoarseLevel needs nodeAvailable().
    uint32_t nodesPerSide(uint32_t level) const { return (settings_.tiles * terrain::kTileQuads / terrain::kPatchQuads) >> level; }
    bool nodeAvailable(uint32_t level, uint32_t x, uint32_t z) const;
    TerrainNode node(uint32_t level, uint32_t x, uint32_t z) const;
    // A node's 9 x 9 heights (u16), row-major (z then x).
    void patchSamples(uint32_t level, uint32_t x, uint32_t z, uint16_t out[terrain::kPatchSamples * terrain::kPatchSamples]) const;

    // Streaming (main thread, once per frame): tiles within `radius` of `focus` are loaded on a
    // background thread; saved tiles beyond 1.5 x radius are dropped. Returns true when tiles
    // came or went.
    bool stream(float3 focus, float radius);
    // Around several points (a server's players): a tile is wanted near any of them.
    bool stream(std::span<const float3> foci, float radius);
    uint64_t residencyRevision() const { return residencyRevision_; }
    uint32_t residentTiles() const { return residentCount_; }
    bool loading() const;  // tiles queued or being read
    // Tiles of a rectangle loaded and kept (however far from the focus) until unpinned (an
    // empty rectangle). For work over a region (generation).
    void pin(TerrainRect r);
    TerrainRect pinned() const { return pinned_; }

    // Editing (main thread). Global sample rectangles, clamped to the grid; their tiles must be
    // resident (rectResident). Heights are world units.
    TerrainRect clampRect(TerrainRect r) const;
    TerrainRect worldRect(float x0, float z0, float x1, float z1) const;
    bool rectResident(TerrainRect r) const;
    void read(TerrainRect r, std::vector<float>& heights) const;
    // `edit` false: the change is the terrain's own (made again the same whenever the tile is), so
    // the tile is not marked as differing from its file or source.
    void write(TerrainRect r, const std::vector<float>& heights, bool edit = true);
    void readMaterials(TerrainRect r, std::vector<uint32_t>& materials) const;
    void writeMaterials(TerrainRect r, const std::vector<uint32_t>& materials, uint32_t kinds = terrain::kChangeMaterials);
    // The material at a sample: full detail where resident, the coarse map's nearest otherwise.
    uint32_t material(int32_t gx, int32_t gz) const;
    // Raw tiles (undo snapshots).
    bool copyTile(uint32_t tx, uint32_t tz, TerrainTileData& out) const;
    void restoreTile(uint32_t tx, uint32_t tz, const TerrainTileData& data);
    // Resident tiles' data in place (nullptr when not resident), and the coarse maps.
    const uint16_t* tileHeights(uint32_t tx, uint32_t tz) const;
    const uint32_t* tileMaterials(uint32_t tx, uint32_t tz) const;
    const std::vector<uint16_t>& coarseHeights() const { return coarse_; }
    const std::vector<uint32_t>& coarseMaterials() const { return coarseMaterials_; }
    uint32_t coarseSide() const { return coarseSide_; }

    // The material layers' description (terrain/terrain_layers.h), kept in terrain.json.
    const std::string& layersJson() const { return layersJson_; }
    void setLayersJson(std::string json);
    // The scatter layers (terrain/terrain_scatter.h), kept in terrain.json too.
    const std::string& scatterJson() const { return scatterJson_; }
    void setScatterJson(std::string json);
    // The generator stack (terrain/terrain_generate.h), kept in terrain.json too ("{}": none).
    const std::string& generatorJson() const { return generatorJson_; }
    void setGeneratorJson(std::string json);

    // What changed: every write and restore appends its rectangle under a new revision.
    // Consumers keep the revision they last saw; false means the log no longer reaches back that
    // far (redo everything).
    uint64_t revision() const { return revision_; }
    // A slide of an endless window is a change of everything (false) unless `acrossSlides`: then
    // the rectangles logged before it come moved into the window as it is now, for a consumer
    // that has followed the slide itself (windowMoved).
    bool changesSince(uint64_t revision, std::vector<TerrainChange>& out, bool acrossSlides = false) const;
    // The window's move in tiles since `seenX, seenZ` (a consumer's last), which become the
    // window's now. False when it is where it was.
    bool windowMoved(int64_t& seenX, int64_t& seenZ, int64_t& dx, int64_t& dz) const
    {
        dx = windowX_ - seenX;
        dz = windowZ_ - seenZ;
        seenX = windowX_;
        seenZ = windowZ_;
        return dx || dz;
    }

    // Level ground pressed into an endless terrain (a game's foundations): heights inside the
    // rectangle (world metres) become `height`, eased back into the land over `margin` metres
    // round it. The ground is made again from the source under it with every stamp over it, so
    // taking one away gives the land back; tiles made later are pressed as they come in. Stamps
    // live with the window and are not saved (a game keeps its own). Main thread; false without
    // a source.
    struct Stamp {
        float x0, z0, x1, z1, height, margin;
    };
    bool stamp(const Stamp& s);
    // Takes away the stamps with that rectangle (all: `all`).
    bool unstamp(float x0, float z0, float x1, float z1, bool all = false);
    size_t stamps() const { return stamps_.size(); }

private:
    struct Tile {
        std::vector<uint16_t> heights;  // kTileSamples^2, empty when not resident
        std::vector<uint32_t> materials;  // kTileSamples^2 while resident
        // Nodes of levels 0..2 (32^2, 16^2, 8^2), valid while resident.
        std::vector<TerrainNode> nodes[terrain::kCoarseLevel];
        bool dirty = false;    // differs from the file
        bool loading = false;  // queued on the loader thread
        uint64_t used = 0;     // last stream() that wanted it
    };
    struct Request {
        int64_t wx, wz;  // world tile
    };
    struct Loaded {
        int64_t wx, wz;
        std::vector<uint16_t> heights;
        std::vector<uint32_t> materials;
    };

    void initLayout(const TerrainSettings& s);
    Tile& tileAt(uint32_t tx, uint32_t tz) { return tiles_[tz * settings_.tiles + tx]; }
    const Tile& tileAt(uint32_t tx, uint32_t tz) const { return tiles_[tz * settings_.tiles + tx]; }
    uint16_t coarseSample(uint32_t cx, uint32_t cz) const { return coarse_[cz * coarseSide_ + cx]; }
    // Nodes of levels 0..3 of a resident tile, and its coarse-map samples, from its heights.
    void buildTileNodes(uint32_t tx, uint32_t tz);
    // Levels 4.. over a rectangle of level-3 nodes (inclusive), from the coarse map.
    // (Levels from `wholeFrom` on: every node, not only those over the rectangle.)
    void buildCoarseNodes(uint32_t x0, uint32_t z0, uint32_t x1, uint32_t z1, uint32_t wholeFrom = ~0u);
    TerrainNode& globalNode(uint32_t level, uint32_t x, uint32_t z)
    {
        return levelNodes_[level][z * nodesPerSide(level) + x];
    }
    void logChange(TerrainRect r, uint32_t kinds);
    // Every tile holding a sample of r (edge samples live in two or four tiles).
    void tilesOf(TerrainRect r, uint32_t& tx0, uint32_t& tz0, uint32_t& tx1, uint32_t& tz1) const;
    void loaderMain();
    void startLoaders(uint32_t count);
    std::string regionPath(uint32_t rx, uint32_t rz) const;
    // Endless: the coarse map's samples of a rectangle of coarse coordinates (inclusive) from the
    // source, and the level-3 nodes of tiles not made yet estimated from them.
    void fillCoarse(uint32_t cx0, uint32_t cz0, uint32_t cx1, uint32_t cz1);
    // Coarse samples of a rectangle of world samples (every kCoarseStep-th from gx0, gz0) made by
    // the source: what a slide's new strips need, made ahead of it on another thread (prefetch).
    struct CoarseBlock {
        int64_t gx0 = 0, gz0 = 0;
        uint32_t w = 0, h = 0;
        std::vector<uint16_t> heights;
        std::vector<uint32_t> materials;
    };
    CoarseBlock coarseBlock(int64_t gx0, int64_t gz0, uint32_t w, uint32_t h) const;
    // The slide (tiles) a focus tile coordinate calls for on one axis (0: none).
    int64_t slideMove(int64_t f) const;
    // The tile rectangles (inclusive) a slide by dx, dz brings in, in the new window.
    template <class F>
    void slideStrips(int64_t dx, int64_t dz, F&& fn) const;
    // Starts making the strips of the slide the focus is about to need.
    void prefetch(float3 focus);
    void dropPrefetch();
    void estimateNodes(uint32_t tx0, uint32_t tz0, uint32_t tx1, uint32_t tz1);
    // Endless: an edited tile's file in editsDir_, written and read.
    std::string editPath(int64_t wx, int64_t wz) const;
    bool writeEdit(int64_t wx, int64_t wz, const Tile& t) const;
    bool readEdit(int64_t wx, int64_t wz, std::vector<uint16_t>& heights, std::vector<uint32_t>& materials) const;
    bool makeTile(int64_t wx, int64_t wz, Loaded& out) const;  // (an endless terrain's, on a loader thread)
    // The stamps over a block of global samples (w x h from gx0, gz0), pressed into its heights.
    bool pressStamps(int64_t gx0, int64_t gz0, uint32_t w, uint32_t h, float* heights) const;
    // The ground of a world rectangle made again from the source, stamped, and written.
    void restamp(float x0, float z0, float x1, float z1);

    TerrainSettings settings_;
    float heightScale_ = 1.0f;
    uint32_t levels_ = 0;
    std::vector<Tile> tiles_;
    std::vector<uint16_t> coarse_;  // every kCoarseStep-th sample, coarseSide_^2
    std::vector<uint32_t> coarseMaterials_;  // the same samples' materials
    std::string layersJson_ = "[]", scatterJson_ = "[]", generatorJson_ = "{}";
    uint32_t coarseSide_ = 0;
    std::vector<std::vector<TerrainNode>> levelNodes_;  // levels kCoarseLevel.. (lower levels: per tile)
    uint32_t dirtyTiles_ = 0, residentCount_ = 0;
    TerrainRect pinned_ = {0, 0, -1, -1};
    bool settingsDirty_ = false;
    uint64_t revision_ = 0, residencyRevision_ = 0, streamFrame_ = 0, layoutRevision_ = 0, slideRevision_ = 0;
    // Endless.
    std::shared_ptr<const TerrainSource> source_;
    int64_t windowX_ = 0, windowZ_ = 0;
    std::string editsDir_, endlessJson_ = "{}";
    std::future<std::vector<CoarseBlock>> prefetch_;
    int64_t prefetchX_ = 0, prefetchZ_ = 0;  // the window it is for
    std::vector<CoarseBlock> ready_;          // during a slide: the prefetched strips
    std::deque<std::pair<uint64_t, TerrainChange>> log_;
    std::vector<Stamp> stamps_;

    // Background tile loads from the region files.
    std::string dir_;
    std::vector<std::thread> loaders_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Request> requests_;
    std::vector<Loaded> loaded_;
    bool quit_ = false;
};

// An endless terrain's source from its terrain.json description ("endless": {"source": "hills",
// ...}); nullptr for one not known. `generatorJson`: the terrain's generator stack.
std::shared_ptr<const TerrainSource> makeTerrainSource(const std::string& endlessJson, const std::string& generatorJson);

// Seeded 2D gradient noise in [-1, 1] and its fractal sum (fBm). Deterministic across platforms.
float terrainNoise(float x, float z, uint32_t seed);
float terrainFbm(float x, float z, uint32_t octaves, uint32_t seed);

}  // namespace fx
