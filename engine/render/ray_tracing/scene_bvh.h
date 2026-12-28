#pragma once

// The scene's ray tracing structure, for the compute-shader tracer (ray_trace.slang): one bottom
// level BVH per mesh over its finest triangles (cooked meshes at load, on the job threads; live
// meshes and terrain patches as they are written), and a top level over the instances, rebuilt
// on the CPU when the set of instances changes and refit when only their transforms do (an
// editor drag, physics, scripts: they all arrive through the renderer's instance rows).
// A rebuild may run on a job thread (update's async): walking an endless terrain changes its
// patches nearly every frame, and a build over thirteen thousand of them took 20-30 ms of the
// main thread each time. Rays trace the last TLAS meanwhile; BLASes written since it began land
// with the new one (applyPending, land), so no record ever points into a BLAS it was not built
// for. The rows it reads are the few that can be traced (candidates_), not every row: a game's
// pools can hold half a million, read whole on every build (4-10 ms).
//
// Everything lives in one storage buffer:
//   header (256 B)  uint byte offsets: TLAS nodes, instance records, BLAS nodes, BLAS triangles;
//                   then the instance count and the TLAS node count
//   TLAS nodes      bvh_builder.h's two-wide nodes; a leaf is one instance record
//   instances       64 B each: world-to-mesh rows (3 x float4), the BLAS's node and triangle bases,
//                   the scene instance it is (bit 31: mirrored), and where in its BLAS to start
// A large instance gets several records, each a subtree of its BLAS (partial re-braiding: Benthin
// et al. 2017): Sponza's meshes each span the whole building, and with one box per instance every
// ray walked dozens of them. Opened largest world box first, to about twice the instances.
//   BLAS nodes      every mesh's nodes (child indices relative to its node base)
//   BLAS triangles  every mesh's triangles (leaf ranges relative to its triangle base)
// A BLAS that changes size moves to the end of its arena; when an arena (or the TLAS) runs out of
// room the buffer is made again, larger, and everything uploaded packed.
//
// Left out: skinned instances (they receive GI, they do not block it), alpha-blended clusters,
// hidden rows. Alpha-masked triangles are kept: the tracer tests their alpha at the hit.

#include "assets/fpak_format.h"
#include "render/ray_tracing/bvh_builder.h"

#include <SDL3/SDL_gpu.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace enki {
class TaskSet;
}

namespace fx {

class GpuDevice;
class ScenePak;

struct SceneBvhStats {
    uint32_t meshes = 0;          // with a BLAS
    uint32_t triangles = 0;       // across every BLAS
    uint32_t instances = 0;       // in the TLAS
    uint32_t records = 0;         // their records (a large instance's BLAS opened into several)
    uint64_t bytes = 0;           // GPU buffer
    float loadBuildMs = 0.0f;     // the cooked meshes' BLAS at load (wall clock)
    float lastTlasMs = 0.0f;      // the last TLAS build or refit (CPU)
    uint32_t tlasBuilds = 0, tlasRefits = 0;
};

class SceneBvh {
public:
    static constexpr uint32_t kHeaderBytes = 256;
    static constexpr uint32_t kInstanceBytes = 64;
    static constexpr uint32_t kInstanceMirrored = 0x80000000u;  // record instance bit: the world matrix flips handedness

    // Terrain patches, which bypass the instance rows: instance slot (identity transform).
    struct ExtraInstance {
        uint32_t instance, mesh;
    };

    ~SceneBvh();
    // The cooked meshes' BLASes built on the job threads from now (they need only the scene file),
    // while the scene uploads and the renderer makes its pipelines; init waits for them.
    void beginBuild(const ScenePak& pak);
    bool init(SDL_GPUDevice* device, const ScenePak& pak);
    void shutdown();

    // The renderer's instance rows (the GPU table's CPU mirror), read on update().
    void setInstanceRows(const std::vector<fpak::InstanceGpu>* rows) { rows_ = rows; }
    // Slots the skinning pass deforms by a vertex function (slot -> record): traced as their still
    // mesh, as physics collides with it. Other skinned instances (characters) are left out.
    void setDeformed(const std::unordered_map<uint32_t, uint32_t>* deformed) { deformed_ = deformed; }
    // A row the renderer changed: shown or hidden, another mesh, or moved.
    void rowChanged(uint32_t slot, const fpak::InstanceGpu& before, const fpak::InstanceGpu& after);
    // A row whose flags the renderer changed in place (setInstanceHidden), read again on update.
    void recheckRow(uint32_t slot);
    // Instances are posed on the GPU (render/posed_instances.h), so the rows here don't have their
    // transforms: the top level is refit there too, from the GPU's rows (bvh_refit.slang), and built again
    // about once a second. `readPoses` puts the transforms into the rows, called before a build reads them.
    bool initRefit(const GpuDevice& gpu);
    // `moved`: this frame has them elsewhere than the last; `every`: refit each so many frames of those.
    void setPosed(bool posed, bool moved, uint32_t every, std::function<void()> readPoses);
    // The terrain's patches in use (replaces the list).
    void setExtraInstances(const std::vector<ExtraInstance>& extra);
    // A mesh's BLAS built ahead (buildMesh: any thread), for setBuilt.
    struct BuiltMesh {
        std::vector<rt::BvhNodeGpu> nodes;
        std::vector<rt::BvhTriangleGpu> triangles;
        rt::Aabb bounds;
    };
    static BuiltMesh buildMesh(std::vector<rt::BvhTriangleGpu> triangles);
    // Replaces a mesh's triangles (mesh space; empty: none), building its BLAS now.
    void setMesh(uint32_t mesh, std::vector<rt::BvhTriangleGpu> triangles) { setBuilt(mesh, buildMesh(std::move(triangles))); }
    void setBuilt(uint32_t mesh, BuiltMesh built);

    // Once a frame before anything traces: builds or refits the TLAS and uploads what changed.
    // async: a build runs on a job thread and lands at a later update (frames trace the last TLAS
    // meanwhile); off where frames must come out the same (captures, test scripts).
    void update(SDL_GPUCommandBuffer* cmd, bool async = false);

    // TLAS builds landed so far, and the count by which every change made so far will have (a
    // build running and another to follow: two more): what probes lit in a changed region wait for.
    uint32_t landed() const { return stats_.tlasBuilds; }
    uint32_t changesLandAt() const
    {
        return stats_.tlasBuilds + (job_ ? 1u : 0u) + (job_ && (rebuild_ || !pending_.empty()) ? 1u : 0u);
    }

    SDL_GPUBuffer* buffer() const { return buffer_; }
    bool ready() const { return buffer_ != nullptr && stats_.tlasBuilds > 0; }  // (async: once the first TLAS lands)
    uint32_t triangles() const { return stats_.triangles; }
    const SceneBvhStats& stats() const { return stats_; }

private:
    struct Blas {
        std::vector<rt::BvhNodeGpu> nodes;
        std::vector<rt::BvhTriangleGpu> triangles;
        rt::Aabb bounds;
        uint32_t nodeBase = 0, nodeRoom = 0;  // where it sits in the arenas, and how much room it has
        uint32_t triBase = 0, triRoom = 0;
        bool uploaded = false;
    };
    struct Record {  // mirrors the GPU instance record
        float inverse[3][4];
        uint32_t nodeBase, triBase, instance, start;  // start: a BLAS node, or a leaf (bvh_builder.h's child)
    };
    static_assert(sizeof(Record) == kInstanceBytes);

    struct GpuRecord {  // mirrors bvh_refit.slang
        float lo[3];
        uint32_t slot;
        float hi[3];
        uint32_t pad;
    };
    // What a TLAS build reads (taken on the main thread) and makes (on any thread).
    struct TlasInput {
        struct Row {
            uint32_t slot, mesh;
            float world[3][4];
        };
        std::vector<Row> rows;  // the rows it includes, in slot order (slot ~0: not that one)
        uint32_t slots = 0;     // how many rows there are
        std::vector<ExtraInstance> extra;
        bool posed = false;  // (some moved on since)
    };
    struct TlasOutput {
        rt::Bvh tlas;
        std::vector<uint32_t> members, meshes;
        std::vector<Record> records;
        std::vector<rt::Aabb> local, boxes;
        rt::BvhLinks links;
        rt::RefitPieces pieces;
        std::vector<std::pair<uint32_t, uint32_t>> bySlot;  // (slot, record), sorted
        std::vector<uint8_t> inTlas;
        std::vector<uint32_t> bySlotAt;
        double raw = 0.0;  // rt::sahRaw
        // For the GPU's refit: per record; subtrees (first, end), then the nodes above, by height.
        std::vector<GpuRecord> gpuRecords;
        std::vector<uint32_t> gpuLists;
        std::vector<std::pair<uint32_t, uint32_t>> gpuLevels;  // where in the lists, and how many (first: the subtrees)
        uint32_t instances = 0;
        float ms = 0.0f;
    };

    void buildBlas(Blas& b, std::vector<rt::BvhTriangleGpu>&& triangles);
    bool place(Blas& b);  // room in the arenas (false: they are full)
    bool include(uint32_t slot, const fpak::InstanceGpu& row) const;
    // A row that may be traced (include, less what depends on its mesh's BLAS).
    static bool candidate(const fpak::InstanceGpu& row)
    {
        return !(row.flags & (fpak::kInstanceHidden | fpak::kInstanceUntraced));
    }
    void recheckCandidates();
    // The world-to-mesh rows of an instance (false: it is scaled to nothing).
    static bool inverse(const float world[3][4], Record& r);
    void applyPending();  // setBuilt's BLASes (no build running)
    void snapshot();      // jobIn_ from the rows and terrain patches as they are
    void buildTlas(const TlasInput& in, TlasOutput& out) const;  // reads blas_, left alone while it runs
    void land();          // jobOut_ becomes the TLAS; the BLASes written since go up with it
    void refitTlas();
    bool ensureBuffer(uint32_t tlasNodes, uint32_t instances, uint32_t blasNodes, uint32_t blasTriangles);
    void stage(uint32_t offset, const void* data, uint32_t bytes);
    void flush(SDL_GPUCommandBuffer* cmd);  // the writes up
    bool stageRefit();                      // what the GPU's refit reads, for the TLAS as it is
    void refitOnGpu(SDL_GPUCommandBuffer* cmd);

    SDL_GPUDevice* device_ = nullptr;
    const ScenePak* pak_ = nullptr;
    const std::vector<fpak::InstanceGpu>* rows_ = nullptr;
    const std::unordered_map<uint32_t, uint32_t>* deformed_ = nullptr;
    std::vector<ExtraInstance> extra_;
    std::vector<Blas> blas_;  // per mesh
    struct TaskDelete {
        void operator()(enki::TaskSet* task) const;
    };
    std::unique_ptr<enki::TaskSet, TaskDelete> building_;  // beginBuild's, until init
    std::unique_ptr<enki::TaskSet, TaskDelete> job_;       // a TLAS build (async), jobIn_ to jobOut_
    TlasInput jobIn_;
    TlasOutput jobOut_;
    std::vector<std::pair<uint32_t, BuiltMesh>> pending_;  // setBuilt's, for applyPending
    std::vector<uint32_t> candidates_, candidateAt_;  // rows that may be traced; per slot: index + 1 (0: not)
    std::vector<uint32_t> recheck_;                   // slots whose flags changed
    bool candidatesSorted_ = false;
    std::chrono::steady_clock::time_point buildStart_;

    // TLAS: per record (in leaf order) its instance (slot, or an extra one: kExtraBit | index), the
    // record, its subtree's box in mesh space and in the world.
    static constexpr uint32_t kExtraBit = 0x80000000u;
    rt::Bvh tlas_;
    std::vector<uint32_t> members_, recordMesh_;
    std::vector<Record> records_;
    std::vector<rt::Aabb> local_, boxes_;
    // For refits of a few moved rows: the tree's links, each slot's records, the tree's cost sum.
    rt::BvhLinks links_;
    rt::RefitPieces pieces_;           // for refits of many, on the job threads
    std::vector<double> pieceRaw_;     // (each piece's part of the cost)
    std::vector<std::pair<uint32_t, uint32_t>> bySlot_;
    double tlasRaw_ = 0.0;
    std::vector<uint8_t> nodeMark_;
    std::vector<uint32_t> refitRecords_, refitNodes_;
    std::vector<uint8_t> inTlas_;      // per slot: has records (2: moved, while refitting)
    std::vector<uint32_t> bySlotAt_;   // per slot: its first entry in bySlot_, when it has records
    std::vector<uint32_t> moved_;      // slots moved since the last update
    std::vector<uint32_t> movedDuringBuild_;  // and since the running build read the rows
    bool rebuild_ = true, tlasUploaded_ = false;
    // Refit on the GPU: while instances are posed there, and after until a build has read rows that are whole.
    bool posed_ = false, stale_ = false, wholeAsked_ = false, refitStaged_ = false;
    bool posesMoved_ = false;  // (since the last build)
    bool posesMoving_ = false;
    uint32_t refitEvery_ = 1, refitTurn_ = 0;
    std::function<void()> readPoses_;
    std::chrono::steady_clock::time_point lastBuild_;
    SDL_GPUComputePipeline *refitRecordsPass_ = nullptr, *refitSubtreesPass_ = nullptr, *refitNodesPass_ = nullptr;
    SDL_GPUBuffer *gpuRecords_ = nullptr, *gpuBoxes_ = nullptr, *gpuLists_ = nullptr;
    uint32_t gpuRecordCap_ = 0, gpuListCap_ = 0;
    std::vector<GpuRecord> refitRecordData_;  // (TlasOutput's, of the TLAS in use)
    std::vector<uint32_t> refitLists_;
    std::vector<std::pair<uint32_t, uint32_t>> refitLevels_;
    std::vector<float> gpuBoxData_;
    uint32_t refitsSinceBuild_ = 0;

    // The buffer and its regions (in elements).
    SDL_GPUBuffer* buffer_ = nullptr;
    uint64_t bufferBytes_ = 0;
    uint32_t tlasNodeCap_ = 0, instanceCap_ = 0, blasNodeCap_ = 0, blasTriCap_ = 0;
    uint32_t tlasNodesAt_ = 0, instancesAt_ = 0, blasNodesAt_ = 0, blasTrisAt_ = 0;  // byte offsets
    uint32_t nodeTop_ = 0, triTop_ = 0;  // arena fill
    bool repack_ = false;                // everything placed and uploaded again

    // Writes point at the data where it lives (BLASes, the TLAS, its records, the header), copied
    // once into the transfer buffer by flush(), before anything can change or free it.
    struct Write {
        uint32_t offset, bytes;
        const void* src;
        SDL_GPUBuffer* to = nullptr;  // (null: buffer_)
    };
    std::vector<Write> writes_;
    uint32_t header_[8] = {};
    SDL_GPUTransferBuffer* upload_ = nullptr;
    uint32_t uploadBytes_ = 0;
    uint32_t uploadIdle_ = 0;  // updates with nothing to upload (a large buffer goes after a while)
    SceneBvhStats stats_;
};

}  // namespace fx
