#include "render/ray_tracing/scene_bvh.h"

#include "assets/scene_pak.h"
#include "core/jobs.h"
#include "core/parallel.h"
#include "core/log.h"
#include "core/profile.h"
#include "gpu/device.h"
#include "gpu/gpu_memory.h"
#include "gpu/gpu_profiler.h"

#include "bvh_refit.shader.h"

#include <TaskScheduler.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <chrono>
#include <cmath>
#include <cstring>

namespace fx {

namespace {

using Clock = std::chrono::steady_clock;

float msSince(Clock::time_point t0) { return std::chrono::duration<float, std::milli>(Clock::now() - t0).count(); }

// Room a BLAS gets in the arenas: a little over its size, so a live mesh or terrain patch that
// grows a bit stays where it is.
uint32_t roomFor(size_t n) { return n ? uint32_t(n + n / 4 + 8) : 0u; }

// A cooked mesh's finest triangles (depth 0 of its cluster DAG), alpha-blended clusters left out.
std::vector<rt::BvhTriangleGpu> cookedTriangles(const ScenePak& pak, uint32_t mesh)
{
    std::vector<rt::BvhTriangleGpu> out;
    using S = fpak::Section;
    uint32_t clusterCount = 0, vertexCount = 0, clusterVertexCount = 0, triangleCount = 0;
    const auto* clusters = pak.view<fpak::ClusterGpu>(S::Clusters, &clusterCount);
    const auto* vertices = pak.view<fpak::VertexGpu>(S::Vertices, &vertexCount);
    const auto* clusterVertices = pak.view<uint32_t>(S::ClusterVertices, &clusterVertexCount);
    const auto* triangles = pak.view<uint32_t>(S::ClusterTriangles, &triangleCount);
    const fpak::MeshGpu& m = pak.meshes()[mesh];
    if (uint64_t(m.clusterOffset) + m.clusterCount > clusterCount)
        return out;
    const auto& materials = pak.materials();
    for (uint32_t c = m.clusterOffset; c < m.clusterOffset + m.clusterCount; ++c) {
        const fpak::ClusterGpu& cl = clusters[c];
        if (cl.depth != 0)
            continue;
        const uint32_t nv = cl.counts & 0xff, nt = cl.counts >> 8 & 0xff, material = cl.counts >> 16;
        if (material < materials.size() && (materials[material].flags & fpak::kMaterialAlphaBlend))
            continue;
        if (uint64_t(cl.vertexOffset) + nv > clusterVertexCount || uint64_t(cl.triangleOffset) + nt > triangleCount)
            continue;
        for (uint32_t t = 0; t < nt; ++t) {
            const uint32_t packed = triangles[cl.triangleOffset + t];
            rt::BvhTriangleGpu tri;
            float* p[3] = {tri.v0, tri.v1, tri.v2};
            bool ok = true;
            for (int k = 0; k < 3 && ok; ++k) {
                const uint32_t g = clusterVertices[cl.vertexOffset + (packed >> (8 * k) & 0xff)];
                if (g >= vertexCount) {
                    ok = false;
                    break;
                }
                const fpak::VertexGpu& v = vertices[g];
                p[k][0] = m.posOffset[0] + float(v.posXY & 0xffff) * m.posScale[0];
                p[k][1] = m.posOffset[1] + float(v.posXY >> 16) * m.posScale[1];
                p[k][2] = m.posOffset[2] + float(v.posZ & 0xffff) * m.posScale[2];
            }
            if (!ok)
                continue;
            tri.id = rt::triangleId(c, t);
            out.push_back(tri);
        }
    }
    return out;
}

using jobs::forRanges;

}  // namespace

void SceneBvh::TaskDelete::operator()(enki::TaskSet* task) const { delete task; }

SceneBvh::~SceneBvh()
{
    if (building_)
        jobs::scheduler().WaitforTask(building_.get());
    if (job_)
        jobs::scheduler().WaitforTask(job_.get());
}

void SceneBvh::beginBuild(const ScenePak& pak)
{
    if (building_)
        return;
    blas_.assign(pak.meshes().size(), Blas{});
    buildStart_ = Clock::now();
    const uint32_t cooked = std::min<uint32_t>(pak.cookedMeshCount(), uint32_t(blas_.size()));
    building_.reset(new enki::TaskSet(cooked, [this, &pak](enki::TaskSetPartition range, uint32_t) {
        FX_ZONE_CAT("BLAS build", Rendering);
        for (uint32_t m = range.start; m < range.end; ++m)
            buildBlas(blas_[m], cookedTriangles(pak, m));
    }));
    jobs::scheduler().AddTaskSetToPipe(building_.get());
}

bool SceneBvh::init(SDL_GPUDevice* device, const ScenePak& pak)
{
    FX_ZONE_CAT("SceneBvh::init", Rendering);
    device_ = device;
    pak_ = &pak;
    beginBuild(pak);  // (when the renderer didn't start it sooner)
    jobs::scheduler().WaitforTask(building_.get());
    building_.reset();
    blas_.resize(pak.meshes().size());  // (meshes added since: built as they are written)
    stats_.loadBuildMs = msSince(buildStart_);  // (since it began: mostly beside other work)
    for (const Blas& b : blas_)
        if (!b.triangles.empty()) {
            ++stats_.meshes;
            stats_.triangles += uint32_t(b.triangles.size());
        }

    // Room for what is written while running: every terrain patch and live block full.
    uint64_t nodes = 0, tris = 0;
    for (const Blas& b : blas_) {
        nodes += roomFor(b.nodes.size());
        tris += roomFor(b.triangles.size());
    }
    const ScenePak::TerrainSlots& ts = pak.terrainSlots();
    const ScenePak::LiveSlots& ls = pak.liveSlots();
    tris += uint64_t(ts.patches) * roomFor(ScenePak::kPatchTriangles) + uint64_t(ls.blocks) * ScenePak::kLiveBlockTriangles;
    nodes += uint64_t(ts.patches) * roomFor(ScenePak::kPatchTriangles / 2) + uint64_t(ls.blocks) * ScenePak::kLiveBlockTriangles / 2;
    const uint32_t instances = uint32_t(pak.instances().size()) + ts.patches;
    repack_ = true;
    if (!ensureBuffer(std::max(instances, 1u), std::max(instances, 1u), uint32_t(std::min<uint64_t>(nodes + 64, 1u << 26)),
                      uint32_t(std::min<uint64_t>(tris + 64, 1u << 26))))
        return false;
    FX_INFO("ray tracing: %u meshes, %u triangles, %.1f MB, BLAS built in %.0f ms", stats_.meshes, stats_.triangles,
            double(bufferBytes_) / (1024.0 * 1024.0), double(stats_.loadBuildMs));
    return true;
}

void SceneBvh::shutdown()
{
    if (building_) {
        jobs::scheduler().WaitforTask(building_.get());
        building_.reset();
    }
    if (job_) {
        jobs::scheduler().WaitforTask(job_.get());
        job_.reset();
    }
    if (!device_)
        return;
    gpumem::releaseBuffer(device_, buffer_);
    buffer_ = nullptr;
    gpumem::releaseTransferBuffer(device_, upload_);
    upload_ = nullptr;
    uploadBytes_ = 0;
    for (SDL_GPUComputePipeline** p : {&refitRecordsPass_, &refitSubtreesPass_, &refitNodesPass_})
        SDL_ReleaseGPUComputePipeline(device_, std::exchange(*p, nullptr));
    for (SDL_GPUBuffer** b : {&gpuRecords_, &gpuBoxes_, &gpuLists_})
        gpumem::releaseBuffer(device_, std::exchange(*b, nullptr));
    gpuRecordCap_ = gpuListCap_ = 0;
    posed_ = stale_ = wholeAsked_ = refitStaged_ = false;
    readPoses_ = nullptr;
    blas_.clear();
    records_.clear();
    members_.clear();
    boxes_.clear();
    local_.clear();
    inTlas_.clear();
    recordMesh_.clear();
    pending_.clear();
    candidates_.clear();
    candidateAt_.clear();
    recheck_.clear();
    moved_.clear();
    movedDuringBuild_.clear();
    rebuild_ = true;
    device_ = nullptr;
    stats_ = {};
}

SceneBvh::BuiltMesh SceneBvh::buildMesh(std::vector<rt::BvhTriangleGpu> triangles)
{
    BuiltMesh out;
    out.triangles = std::move(triangles);
    if (out.triangles.empty())
        return out;
    rt::Bvh bvh;
    rt::buildTriangles(out.triangles, bvh);
    out.bounds = rt::rootBounds(bvh);
    out.nodes = std::move(bvh.nodes);
    return out;
}

void SceneBvh::buildBlas(Blas& b, std::vector<rt::BvhTriangleGpu>&& triangles)
{
    BuiltMesh built = buildMesh(std::move(triangles));
    b.triangles = std::move(built.triangles);
    b.nodes = std::move(built.nodes);
    b.bounds = built.bounds;
    b.uploaded = false;
}

bool SceneBvh::place(Blas& b)
{
    const uint32_t n = uint32_t(b.nodes.size()), t = uint32_t(b.triangles.size());
    if (n <= b.nodeRoom && t <= b.triRoom)
        return true;
    const uint32_t nr = roomFor(n), tr = roomFor(t);
    if (uint64_t(nodeTop_) + nr > blasNodeCap_ || uint64_t(triTop_) + tr > blasTriCap_)
        return false;
    b.nodeBase = nodeTop_;
    b.nodeRoom = nr;
    b.triBase = triTop_;
    b.triRoom = tr;
    nodeTop_ += nr;
    triTop_ += tr;
    return true;
}

void SceneBvh::setBuilt(uint32_t mesh, BuiltMesh built)
{
    if (mesh >= blas_.size())
        return;
    pending_.push_back({mesh, std::move(built)});  // (a TLAS build may be reading the BLASes: applyPending)
}

void SceneBvh::applyPending()
{
    for (auto& [mesh, built] : pending_) {
        Blas& b = blas_[mesh];
        const bool had = !b.triangles.empty();
        stats_.triangles -= uint32_t(b.triangles.size());
        b.triangles = std::move(built.triangles);
        b.nodes = std::move(built.nodes);
        b.bounds = built.bounds;
        b.uploaded = false;
        stats_.triangles += uint32_t(b.triangles.size());
        stats_.meshes += uint32_t(!b.triangles.empty()) - uint32_t(had);
        if (!b.triangles.empty() && !place(b))
            repack_ = true;
    }
    if (!pending_.empty())
        rebuild_ = true;  // (their instances' bounds and records)
    pending_.clear();
}

void SceneBvh::rowChanged(uint32_t slot, const fpak::InstanceGpu& before, const fpak::InstanceGpu& after)
{
    if (!device_)
        return;
    if ((before.flags ^ after.flags) & (fpak::kInstanceHidden | fpak::kInstanceUntraced))
        recheck_.push_back(slot);
    const bool was = include(slot, before), is = include(slot, after);
    if (was != is || (is && before.mesh != after.mesh)) {
        rebuild_ = true;
        return;
    }
    if (is && std::memcmp(before.world, after.world, sizeof(before.world)) != 0)
        moved_.push_back(slot);
}

void SceneBvh::recheckRow(uint32_t slot)
{
    if (!device_)
        return;
    recheck_.push_back(slot);
    rebuild_ = true;
}

void SceneBvh::recheckCandidates()
{
    FX_ZONE_CAT("SceneBvh::recheckCandidates", Rendering);
    const auto& rows = *rows_;
    if (candidateAt_.size() != rows.size()) {  // (first: every row)
        candidates_.clear();
        candidateAt_.assign(rows.size(), 0);
        for (uint32_t s = 0; s < rows.size(); ++s)
            if (candidate(rows[s])) {
                candidates_.push_back(s);
                candidateAt_[s] = uint32_t(candidates_.size());
            }
        candidatesSorted_ = true;
        recheck_.clear();
        return;
    }
    for (const uint32_t s : recheck_) {
        if (s >= rows.size())
            continue;
        const bool want = candidate(rows[s]);
        if (want && !candidateAt_[s]) {
            candidates_.push_back(s);
            candidateAt_[s] = uint32_t(candidates_.size());
            candidatesSorted_ = false;
        } else if (!want && candidateAt_[s]) {
            const uint32_t at = candidateAt_[s] - 1, last = candidates_.back();
            candidates_[at] = last;
            candidateAt_[last] = at + 1;
            candidates_.pop_back();
            candidateAt_[s] = 0;
            candidatesSorted_ = false;
        }
    }
    recheck_.clear();
}

void SceneBvh::setExtraInstances(const std::vector<ExtraInstance>& extra)
{
    extra_ = extra;
    rebuild_ = true;
}

bool SceneBvh::include(uint32_t slot, const fpak::InstanceGpu& row) const
{
    const bool character = (row.flags & fpak::kInstanceSkinned) && !(deformed_ && deformed_->count(slot));
    return !(row.flags & (fpak::kInstanceHidden | fpak::kInstanceUntraced)) && !character && row.mesh < blas_.size() &&
           !blas_[row.mesh].triangles.empty();
}

bool SceneBvh::inverse(const float world[3][4], Record& r)
{
    const float(*m)[4] = world;
    const float c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1];
    const float c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2];
    const float c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    const float det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    if (!(std::fabs(det) > 1e-18f))
        return false;
    const float id = 1.0f / det;
    float a[3][3];  // the inverse of the 3x3 part
    a[0][0] = c00 * id;
    a[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id;
    a[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
    a[1][0] = c01 * id;
    a[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id;
    a[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
    a[2][0] = c02 * id;
    a[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id;
    a[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j)
            r.inverse[i][j] = a[i][j];
        r.inverse[i][3] = -(a[i][0] * m[0][3] + a[i][1] * m[1][3] + a[i][2] * m[2][3]);
    }
    r.instance = (r.instance & ~kInstanceMirrored) | (det < 0.0f ? kInstanceMirrored : 0u);
    return true;
}

namespace {

rt::Aabb worldBox(const float world[3][4], const rt::Aabb& local)
{
    // The box round its eight corners: along each world axis, each of its own axes adds the smaller
    // or the larger of its two ends (the same floats as going through the corners).
    float lo[3], hi[3];
    for (int r = 0; r < 3; ++r) {
        float a[3], b[3];
        for (int c = 0; c < 3; ++c) {
            const float x = world[r][c] * local.lo[c], y = world[r][c] * local.hi[c];
            a[c] = x < y ? x : y;
            b[c] = x < y ? y : x;
        }
        lo[r] = a[0] + a[1] + a[2] + world[r][3];
        hi[r] = b[0] + b[1] + b[2] + world[r][3];
    }
    rt::Aabb box;
    box.grow(lo);
    box.grow(hi);
    return box;
}

rt::Aabb childBox(const rt::BvhNodeGpu& n, bool right)
{
    rt::Aabb b;
    const float* lo = right ? n.rightLo : n.leftLo;
    const float* hi = right ? n.rightHi : n.leftHi;
    if (lo[0] >= 1e29f)
        return b;  // (empty)
    b.grow(lo);
    b.grow(hi);
    return b;
}

const float kIdentity[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};

}  // namespace

void SceneBvh::snapshot()
{
    FX_ZONE_CAT("SceneBvh::snapshot", Rendering);
    if (posed_ && readPoses_)
        readPoses_();
    jobIn_.posed = posed_;
    posesMoved_ = false;
    lastBuild_ = Clock::now();
    const auto& rows = *rows_;
    if (!candidatesSorted_) {
        std::sort(candidates_.begin(), candidates_.end());
        for (uint32_t i = 0; i < candidates_.size(); ++i)
            candidateAt_[candidates_[i]] = i + 1;
        candidatesSorted_ = true;
    }
    jobIn_.slots = uint32_t(rows.size());
    jobIn_.rows.resize(candidates_.size());
    forRanges(uint32_t(candidates_.size()), 2048, [&](uint32_t first, uint32_t end) {
        for (uint32_t i = first; i < end; ++i) {
            const uint32_t s = candidates_[i];
            TlasInput::Row& r = jobIn_.rows[i];
            r.slot = include(s, rows[s]) ? s : ~0u;
            r.mesh = rows[s].mesh;
            std::memcpy(r.world, rows[s].world, sizeof(r.world));
        }
    });
    jobIn_.extra = extra_;
    rebuild_ = false;
    moved_.clear();  // (the build reads the rows as they are now)
}

void SceneBvh::buildTlas(const TlasInput& in, TlasOutput& out) const
{
    const auto t0 = Clock::now();
    // The instances: one entry each, its BLAS whole.
    struct Entry {
        uint32_t member, start;
        rt::Aabb local, world;
        float area;
    };
    std::vector<Entry> entries;
    std::vector<Record> base;  // per member: its record without the start
    std::vector<uint32_t> memberIds, memberMesh;
    std::vector<const float (*)[4]> memberWorld;
    auto add = [&](uint32_t member, uint32_t instance, const float world[3][4], uint32_t mesh) {
        Record r = {};
        r.instance = instance;
        if (!inverse(world, r))
            return;
        const Blas& b = blas_[mesh];
        r.nodeBase = b.nodeBase;
        r.triBase = b.triBase;
        const rt::Aabb w = worldBox(world, b.bounds);
        entries.push_back({uint32_t(memberIds.size()), 0u, b.bounds, w, w.area()});
        memberIds.push_back(member);
        memberMesh.push_back(mesh);
        memberWorld.push_back(world);
        base.push_back(r);
    };
    for (const TlasInput::Row& r : in.rows)
        if (r.slot != ~0u)
            add(r.slot, r.slot, r.world, r.mesh);
    for (uint32_t e = 0; e < in.extra.size(); ++e) {
        const ExtraInstance& x = in.extra[e];
        if (x.mesh < blas_.size() && !blas_[x.mesh].triangles.empty())
            add(kExtraBit | e, x.instance, kIdentity, x.mesh);
    }

    // Partial re-braiding: open the largest boxes into their BLAS's two children, to about twice
    // the instances, never boxes much smaller than the scene's 1/10000.
    rt::Aabb scene;
    for (const Entry& e : entries)
        scene.grow(e.world);
    const float minArea = scene.area() * 1e-4f;
    const size_t budget = entries.size() * 2;
    auto less = [](const Entry& a, const Entry& b) { return a.area < b.area; };
    std::make_heap(entries.begin(), entries.end(), less);
    std::vector<Entry> done;
    done.reserve(budget);
    while (!entries.empty()) {
        std::pop_heap(entries.begin(), entries.end(), less);
        const Entry e = entries.back();
        entries.pop_back();
        const bool canOpen = !(e.start & rt::kLeafBit) && e.area > minArea && entries.size() + done.size() + 2 <= budget;
        if (!canOpen) {
            done.push_back(e);
            continue;
        }
        const rt::BvhNodeGpu& n = blas_[memberMesh[e.member]].nodes[e.start];
        for (int side = 0; side < 2; ++side) {
            const uint32_t c = side ? n.right : n.left;
            if ((c & rt::kLeafBit) && (c & rt::kLeafCountMask) == 0)
                continue;  // (an empty child)
            Entry child;
            child.member = e.member;
            child.start = c;
            child.local = childBox(n, side != 0);
            child.world = worldBox(memberWorld[e.member], child.local);
            child.area = child.world.area();
            entries.push_back(child);
            std::push_heap(entries.begin(), entries.end(), less);
        }
    }

    std::vector<rt::Aabb> boxes(done.size());
    for (size_t i = 0; i < done.size(); ++i)
        boxes[i] = done[i].world;
    rt::build(boxes.data(), uint32_t(boxes.size()), 1, out.tlas);
    // Records in leaf order, so a leaf's first is its record (and refits read boxes in that order).
    out.members.resize(done.size());
    out.meshes.resize(done.size());
    out.records.resize(done.size());
    out.local.resize(done.size());
    out.boxes.resize(done.size());
    for (size_t i = 0; i < out.tlas.order.size(); ++i) {
        const Entry& e = done[out.tlas.order[i]];
        out.members[i] = memberIds[e.member];
        out.meshes[i] = memberMesh[e.member];
        out.records[i] = base[e.member];
        out.records[i].start = e.start;
        out.local[i] = e.local;
        out.boxes[i] = e.world;
        out.tlas.order[i] = uint32_t(i);
    }
    rt::links(out.tlas, uint32_t(done.size()), out.links);
    rt::pieces(out.tlas, 512, out.pieces);
    out.bySlot.clear();
    for (uint32_t i = 0; i < uint32_t(out.members.size()); ++i)
        if (!(out.members[i] & kExtraBit))
            out.bySlot.push_back({out.members[i], i});
    std::sort(out.bySlot.begin(), out.bySlot.end());
    out.raw = rt::sahRaw(out.tlas);
    // For a refit on the GPU: subtrees small enough for a thread each, then what is above them by height.
    out.gpuRecords.resize(out.members.size());
    for (size_t i = 0; i < out.members.size(); ++i) {
        GpuRecord& r = out.gpuRecords[i];
        std::memcpy(r.lo, out.local[i].lo, sizeof(r.lo));
        std::memcpy(r.hi, out.local[i].hi, sizeof(r.hi));
        r.slot = out.members[i] & kExtraBit ? ~0u : out.members[i];
        r.pad = 0;
    }
    rt::RefitPieces small;
    rt::pieces(out.tlas, 48, small);
    out.gpuLists.clear();
    for (const auto& [first, end] : small.subtrees) {
        out.gpuLists.push_back(first);
        out.gpuLists.push_back(end);
    }
    out.gpuLevels.assign(1, {0u, uint32_t(small.subtrees.size())});
    std::vector<uint32_t> height(out.tlas.nodes.size(), 0);
    std::vector<std::vector<uint32_t>> levels;
    for (const uint32_t n : small.above) {  // (children first)
        uint32_t h = 0;
        for (const uint32_t c : {out.tlas.nodes[n].left, out.tlas.nodes[n].right})
            if (!(c & rt::kLeafBit))
                h = std::max(h, height[c]);
        height[n] = h + 1;
        if (levels.size() <= h)
            levels.resize(h + 1);
        levels[h].push_back(n);
    }
    for (const std::vector<uint32_t>& level : levels) {
        out.gpuLevels.push_back({uint32_t(out.gpuLists.size()), uint32_t(level.size())});
        out.gpuLists.insert(out.gpuLists.end(), level.begin(), level.end());
    }
    // Which slots it has, and where their records are.
    out.inTlas.assign(in.slots, 0);
    for (const TlasInput::Row& r : in.rows)
        if (r.slot < in.slots)
            out.inTlas[r.slot] = 1;
    out.bySlotAt.resize(in.slots);
    for (uint32_t i = uint32_t(out.bySlot.size()); i-- > 0;)
        if (out.bySlot[i].first < in.slots)
            out.bySlotAt[out.bySlot[i].first] = i;
    out.instances = uint32_t(memberIds.size());
    out.ms = msSince(t0);
}

void SceneBvh::land()
{
    FX_ZONE_CAT("SceneBvh::land", Rendering);
    std::swap(tlas_, jobOut_.tlas);
    std::swap(members_, jobOut_.members);
    std::swap(recordMesh_, jobOut_.meshes);
    std::swap(records_, jobOut_.records);
    std::swap(local_, jobOut_.local);
    std::swap(boxes_, jobOut_.boxes);
    std::swap(links_, jobOut_.links);
    std::swap(pieces_, jobOut_.pieces);
    std::swap(bySlot_, jobOut_.bySlot);
    std::swap(refitRecordData_, jobOut_.gpuRecords);
    std::swap(refitLists_, jobOut_.gpuLists);
    std::swap(refitLevels_, jobOut_.gpuLevels);
    refitStaged_ = false;
    if (!jobIn_.posed)
        stale_ = wholeAsked_ = false;
    tlasRaw_ = jobOut_.raw;
    std::swap(inTlas_, jobOut_.inTlas);
    std::swap(bySlotAt_, jobOut_.bySlotAt);
    // Rows moved while it was built (refit into the last TLAS): into this one too.
    moved_.insert(moved_.end(), movedDuringBuild_.begin(), movedDuringBuild_.end());
    movedDuringBuild_.clear();
    refitsSinceBuild_ = 0;
    tlasUploaded_ = false;
    stats_.instances = jobOut_.instances;
    stats_.records = uint32_t(records_.size());
    ++stats_.tlasBuilds;
    stats_.lastTlasMs = jobOut_.ms;

    // The buffer, larger if need be (made again: every BLAS placed again, so the records take
    // their bases now), and the BLASes built since the last TLAS: they land with it, so a record
    // never points into a BLAS it was not built for.
    if (!ensureBuffer(uint32_t(tlas_.nodes.size()), uint32_t(records_.size()), nodeTop_, triTop_))
        return;
    forRanges(uint32_t(records_.size()), 8192, [&](uint32_t first, uint32_t end) {
        for (uint32_t i = first; i < end; ++i) {
            records_[i].nodeBase = blas_[recordMesh_[i]].nodeBase;
            records_[i].triBase = blas_[recordMesh_[i]].triBase;
        }
    });
    for (Blas& b : blas_) {
        if (b.uploaded || b.triangles.empty())
            continue;
        stage(blasNodesAt_ + b.nodeBase * uint32_t(sizeof(rt::BvhNodeGpu)), b.nodes.data(),
              uint32_t(b.nodes.size() * sizeof(rt::BvhNodeGpu)));
        stage(blasTrisAt_ + b.triBase * uint32_t(sizeof(rt::BvhTriangleGpu)), b.triangles.data(),
              uint32_t(b.triangles.size() * sizeof(rt::BvhTriangleGpu)));
        b.uploaded = true;
    }
}

void SceneBvh::refitTlas()
{
    const auto t0 = Clock::now();
    const auto& rows = *rows_;
    // The moved rows' records (a row opened into its BLAS's children has several).
    refitRecords_.clear();
    for (const uint32_t s : moved_)
        if (s < inTlas_.size() && inTlas_[s] == 1) {
            inTlas_[s] = 2;  // (once)
            for (size_t i = bySlotAt_[s]; i < bySlot_.size() && bySlot_[i].first == s; ++i)
                refitRecords_.push_back(bySlot_[i].second);
        }
    for (const uint32_t s : moved_)
        if (s < inTlas_.size() && inTlas_[s] == 2)
            inTlas_[s] = 1;
    moved_.clear();
    if (refitRecords_.empty())
        return;
    std::atomic<bool> degenerate = false;
    forRanges(uint32_t(refitRecords_.size()), 512, [&](uint32_t first, uint32_t end) {
        for (uint32_t k = first; k < end; ++k) {
            const uint32_t i = refitRecords_[k], s = members_[i];
            if (!inverse(rows[s].world, records_[i])) {
                degenerate = true;  // (scaled to nothing: dropped by a rebuild)
                continue;
            }
            boxes_[i] = worldBox(rows[s].world, local_[i]);
        }
    });
    // A few: only their leaves' paths to the root are refit, and only those go up (a whole refit
    // and upload of a 17k-record tree for the player moving was ~1.5 ms a frame).
    const bool partial = refitRecords_.size() * 16 < records_.size() && links_.parent.size() == tlas_.nodes.size();
    if (partial) {
        nodeMark_.resize(tlas_.nodes.size(), 0);
        refitNodes_.clear();
        for (const uint32_t i : refitRecords_)
            for (uint32_t n = i < links_.leafOf.size() ? links_.leafOf[i] : ~0u; n != ~0u && !nodeMark_[n]; n = links_.parent[n]) {
                nodeMark_[n] = 1;
                refitNodes_.push_back(n);
            }
        std::sort(refitNodes_.begin(), refitNodes_.end(), std::greater<uint32_t>());
        rt::refitNodes(boxes_.data(), tlas_, refitNodes_.data(), refitNodes_.size(), tlasRaw_);
        for (const uint32_t n : refitNodes_)
            nodeMark_[n] = 0;
        if (tlasUploaded_ && buffer_) {
            for (const uint32_t n : refitNodes_)
                stage(tlasNodesAt_ + n * uint32_t(sizeof(rt::BvhNodeGpu)), &tlas_.nodes[n], uint32_t(sizeof(rt::BvhNodeGpu)));
            for (const uint32_t i : refitRecords_)
                stage(instancesAt_ + i * kInstanceBytes, &records_[i], kInstanceBytes);
        }
    } else {
        // Many (a pile of bodies): the whole tree, its subtrees side by side, then what is above them.
        pieceRaw_.assign(pieces_.subtrees.size(), 0.0);
        forRanges(uint32_t(pieces_.subtrees.size()), 4, [&](uint32_t first, uint32_t end) {
            for (uint32_t p = first; p < end; ++p)
                pieceRaw_[p] = rt::refitRange(boxes_.data(), tlas_, pieces_.subtrees[p].first, pieces_.subtrees[p].second);
        });
        tlasRaw_ = 0.0;
        for (const double raw : pieceRaw_)
            tlasRaw_ += raw;
        for (const uint32_t n : pieces_.above)
            tlasRaw_ += rt::refitRange(boxes_.data(), tlas_, n, n + 1);
        tlasUploaded_ = false;
    }
    ++refitsSinceBuild_;
    // Moved far enough that the tree no longer fits them: build it again.
    if (degenerate || rt::sahCostOf(tlas_, tlasRaw_) > 1.5f * tlas_.cost)
        rebuild_ = true;
    ++stats_.tlasRefits;
    stats_.lastTlasMs = msSince(t0);
}

bool SceneBvh::ensureBuffer(uint32_t tlasNodes, uint32_t instances, uint32_t blasNodes, uint32_t blasTriangles)
{
    if (buffer_ && !repack_ && tlasNodes <= tlasNodeCap_ && instances <= instanceCap_ && blasNodes <= blasNodeCap_ &&
        blasTriangles <= blasTriCap_)
        return true;
    // Larger: the TLAS with room to grow, the arenas at what they need (packed) plus a quarter.
    tlasNodeCap_ = std::max(tlasNodeCap_, tlasNodes + tlasNodes / 2 + 16);
    instanceCap_ = std::max(instanceCap_, instances + instances / 2 + 16);
    uint64_t packedNodes = 0, packedTris = 0;
    for (const Blas& b : blas_) {
        packedNodes += roomFor(b.nodes.size());
        packedTris += roomFor(b.triangles.size());
    }
    blasNodeCap_ = uint32_t(std::max<uint64_t>({blasNodes, packedNodes + packedNodes / 4 + 64, blasNodeCap_}));
    blasTriCap_ = uint32_t(std::max<uint64_t>({blasTriangles, packedTris + packedTris / 4 + 64, blasTriCap_}));
    tlasNodesAt_ = kHeaderBytes;
    instancesAt_ = tlasNodesAt_ + tlasNodeCap_ * uint32_t(sizeof(rt::BvhNodeGpu));
    blasNodesAt_ = instancesAt_ + instanceCap_ * kInstanceBytes;
    const uint64_t trisAt = uint64_t(blasNodesAt_) + uint64_t(blasNodeCap_) * sizeof(rt::BvhNodeGpu);
    const uint64_t bytes = trisAt + uint64_t(blasTriCap_) * sizeof(rt::BvhTriangleGpu);
    if (bytes > 0x7fffffffull) {
        FX_ERROR("ray tracing: the scene needs %.0f MB, more than a buffer holds", double(bytes) / (1024.0 * 1024.0));
        return false;
    }
    blasTrisAt_ = uint32_t(trisAt);
    gpumem::releaseBuffer(device_, buffer_);
    SDL_GPUBufferCreateInfo info = {};
    info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
    info.size = uint32_t(bytes);
    buffer_ = gpumem::createBuffer("Ray tracing", device_, &info);
    if (!buffer_) {
        FX_ERROR("ray tracing: %s", SDL_GetError());
        return false;
    }
    gpumem::setBufferName(device_, buffer_, "ray tracing bvh");
    bufferBytes_ = bytes;
    stats_.bytes = bytes;
    // Everything packed again from the start of the arenas.
    nodeTop_ = triTop_ = 0;
    for (Blas& b : blas_) {
        b.nodeRoom = b.triRoom = 0;
        b.uploaded = false;
        if (!b.triangles.empty())
            place(b);
    }
    writes_.clear();
    repack_ = false;  // (the records take the new bases: land)
    return true;
}

void SceneBvh::stage(uint32_t offset, const void* data, uint32_t bytes)
{
    if (bytes)
        writes_.push_back({offset, bytes, data});
}

void SceneBvh::update(SDL_GPUCommandBuffer* cmd, bool async)
{
    if (!device_ || !rows_)
        return;
    FX_ZONE_CAT("SceneBvh::update", Rendering);
    recheckCandidates();
    bool landed = false;
    if (job_ && (!async || job_->GetIsComplete())) {
        jobs::scheduler().WaitforTask(job_.get());
        job_.reset();
        land();
        landed = true;
    }
    const bool building = job_ != nullptr;
    // (While frames are not to repeat: the next build starts a frame after the last landed, each of them work for
    // this thread; and while a crowd moves, of which some come and go all the time, not at once.)
    const bool waits = async && (landed || (posed_ && Clock::now() - lastBuild_ < std::chrono::milliseconds(200)));
    if (posed_) {
        stale_ = true;
        wholeAsked_ = false;
        // (they move on: the tree fits them less and less)
        if (posesMoved_ && Clock::now() - lastBuild_ > std::chrono::seconds(1))
            rebuild_ = true;
    } else if (stale_ && !wholeAsked_) {
        wholeAsked_ = true;
        rebuild_ = true;
    }
    if (stale_ && !moved_.empty()) {  // (the GPU's refit reads its rows as they are)
        if (building)
            movedDuringBuild_.insert(movedDuringBuild_.end(), moved_.begin(), moved_.end());
        moved_.clear();
    }
    // Moved rows: refit (while a build runs, into this TLAS and, once it lands, into that one),
    // unless a build starts now and reads them as they are.
    if (!moved_.empty() && (building || async || !(rebuild_ || !pending_.empty()))) {
        if (building)
            movedDuringBuild_.insert(movedDuringBuild_.end(), moved_.begin(), moved_.end());
        refitTlas();
    }
    flush(cmd);  // (before applyPending replaces BLASes the writes read)
    if (!building && !waits && (rebuild_ || !pending_.empty())) {
        applyPending();
        snapshot();
        if (async) {
            job_.reset(new enki::TaskSet(1, [this](enki::TaskSetPartition, uint32_t) {
                FX_ZONE_CAT("TLAS build", Rendering);
                buildTlas(jobIn_, jobOut_);
            }));
            job_->m_Priority = enki::TASK_PRIORITY_LOW;  // (long: not in the way of a frame's own tasks)
            jobs::scheduler().AddTaskSetToPipe(job_.get());
        } else {
            buildTlas(jobIn_, jobOut_);
            land();
            flush(cmd);
        }
    }
    if (stale_)
        refitOnGpu(cmd);
    if (writes_.empty() && upload_ && uploadBytes_ > (16u << 20) && ++uploadIdle_ > 600) {
        // A big transfer buffer (the load's) is not kept long once nothing needs it.
        gpumem::releaseTransferBuffer(device_, upload_);
        upload_ = nullptr;
        uploadBytes_ = 0;
    }
}

bool SceneBvh::initRefit(const GpuDevice& gpu)
{
    refitRecordsPass_ = gpu.createComputePipeline(shaders::bvh_refit_cs_records);
    refitSubtreesPass_ = gpu.createComputePipeline(shaders::bvh_refit_cs_subtrees);
    refitNodesPass_ = gpu.createComputePipeline(shaders::bvh_refit_cs_nodes);
    return refitRecordsPass_ && refitSubtreesPass_ && refitNodesPass_;
}

void SceneBvh::setPosed(bool posed, bool moved, uint32_t every, std::function<void()> readPoses)
{
    posesMoved_ |= moved;
    posesMoving_ = moved;
    refitEvery_ = every;
    posed_ = posed && refitNodesPass_;
    readPoses_ = std::move(readPoses);
}

bool SceneBvh::stageRefit()
{
    FX_ZONE_CAT("SceneBvh::stageRefit", Rendering);
    if (refitStaged_)
        return true;
    const uint32_t records = uint32_t(refitRecordData_.size()), lists = uint32_t(refitLists_.size());
    const auto make = [&](SDL_GPUBuffer*& b, uint32_t bytes, bool written, const char* name) {
        gpumem::releaseBuffer(device_, b);
        SDL_GPUBufferCreateInfo info = {};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | (written ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE : 0u);
        info.size = bytes;
        b = gpumem::createBuffer("Ray tracing", device_, &info);
        if (b)
            gpumem::setBufferName(device_, b, name);
    };
    if (records > gpuRecordCap_) {
        gpuRecordCap_ = records + records / 2 + 64;
        make(gpuRecords_, gpuRecordCap_ * uint32_t(sizeof(GpuRecord)), false, "bvh refit records");
        make(gpuBoxes_, gpuRecordCap_ * 32, true, "bvh refit boxes");
    }
    if (lists > gpuListCap_) {
        gpuListCap_ = lists + lists / 2 + 64;
        make(gpuLists_, gpuListCap_ * 4, false, "bvh refit lists");
    }
    if (!gpuRecords_ || !gpuBoxes_ || !gpuLists_) {
        gpuRecordCap_ = gpuListCap_ = 0;
        return false;
    }
    gpuBoxData_.resize(size_t(records) * 8);
    forRanges(records, 8192, [&](uint32_t first, uint32_t end) {
        for (uint32_t i = first; i < end; ++i) {
            std::memcpy(&gpuBoxData_[size_t(i) * 8], boxes_[i].lo, 12);
            std::memcpy(&gpuBoxData_[size_t(i) * 8 + 4], boxes_[i].hi, 12);
        }
    });
    writes_.push_back({0, records * uint32_t(sizeof(GpuRecord)), refitRecordData_.data(), gpuRecords_});
    writes_.push_back({0, records * 32, gpuBoxData_.data(), gpuBoxes_});
    writes_.push_back({0, lists * 4, refitLists_.data(), gpuLists_});
    refitStaged_ = true;
    return true;
}

void SceneBvh::refitOnGpu(SDL_GPUCommandBuffer* cmd)
{
    if (!ready() || refitRecordData_.empty() || !refitNodesPass_)
        return;
    if (!refitStaged_) {
        if (!stageRefit())
            return;
        flush(cmd);
    } else if (posesMoving_ && ++refitTurn_ < refitEvery_) {
        return;
    }
    refitTurn_ = 0;
    FX_GPU_PASS(cmd, "bvh refit");
    struct {
        uint32_t count, first, nodesAt, recordsAt;
    } u = {uint32_t(refitRecordData_.size()), 0, tlasNodesAt_, instancesAt_};
    // (a pass each: every one reads what the one before wrote)
    const auto run = [&](SDL_GPUComputePipeline* pipeline) {
        if (!u.count)
            return;
        SDL_PushGPUComputeUniformData(cmd, 0, &u, sizeof(u));
        const SDL_GPUStorageBufferReadWriteBinding rw[2] = {{buffer_, false}, {gpuBoxes_, false}};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, rw, 2);
        SDL_BindGPUComputePipeline(pass, pipeline);
        SDL_GPUBuffer* const ro[3] = {pak_->sceneBuffer(), gpuRecords_, gpuLists_};
        SDL_BindGPUComputeStorageBuffers(pass, 0, ro, 3);
        SDL_DispatchGPUCompute(pass, (u.count + 63) / 64, 1, 1);
        SDL_EndGPUComputePass(pass);
    };
    run(refitRecordsPass_);
    for (size_t l = 0; l < refitLevels_.size(); ++l) {
        u.first = refitLevels_[l].first;
        u.count = refitLevels_[l].second;
        run(l ? refitNodesPass_ : refitSubtreesPass_);
    }
    ++stats_.tlasRefits;
}

void SceneBvh::flush(SDL_GPUCommandBuffer* cmd)
{
    FX_ZONE_CAT("SceneBvh::flush", Rendering);
    if (!buffer_) {
        writes_.clear();
        return;
    }
    if (!tlasUploaded_) {
        const uint32_t header[8] = {tlasNodesAt_, instancesAt_, blasNodesAt_, blasTrisAt_, uint32_t(records_.size()),
                                    uint32_t(tlas_.nodes.size()), 0, 0};
        std::memcpy(header_, header, sizeof(header));
        stage(0, header_, sizeof(header_));
        stage(tlasNodesAt_, tlas_.nodes.data(), uint32_t(tlas_.nodes.size() * sizeof(rt::BvhNodeGpu)));
        stage(instancesAt_, records_.data(), uint32_t(records_.size() * kInstanceBytes));
        tlasUploaded_ = true;
    }
    if (writes_.empty())
        return;
    uploadIdle_ = 0;
    uint64_t total = 0;
    for (const Write& w : writes_)
        total += w.bytes;
    const uint32_t bytes = uint32_t(std::min<uint64_t>(total, 0xffffffffu));
    // Made again only to grow, to a power of two (making one is 1–8 ms: made for each slightly
    // larger upload, and again after the load's, it was most of this update while walking).
    if (bytes > uploadBytes_) {
        gpumem::releaseTransferBuffer(device_, upload_);
        SDL_GPUTransferBufferCreateInfo t = {};
        t.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        t.size = 4u << 20;
        while (t.size < bytes && t.size < (1u << 31))
            t.size <<= 1;
        upload_ = gpumem::createTransferBuffer("Ray tracing", device_, &t, "ray tracing upload");
        uploadBytes_ = upload_ ? t.size : 0;
        if (!upload_) {
            FX_ERROR("ray tracing: %s", SDL_GetError());
            writes_.clear();
            return;
        }
    }
    uint8_t* mapped = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device_, upload_, true));
    if (mapped) {
        // (A whole tree is megabytes: by several threads.)
        struct Part {
            uint8_t* to;
            const uint8_t* from;
            uint32_t bytes;
        };
        std::vector<Part> parts;
        uint32_t at = 0;
        for (const Write& w : writes_) {
            for (uint32_t done = 0; done < w.bytes; done += 256u << 10)
                if (total > (512u << 10))
                    parts.push_back({mapped + at + done, static_cast<const uint8_t*>(w.src) + done, std::min(w.bytes - done, 256u << 10)});
                else if (!done)
                    std::memcpy(mapped + at, w.src, w.bytes);
            at += w.bytes;
        }
        forRanges(uint32_t(parts.size()), 1, [&](uint32_t first, uint32_t end) {
            for (uint32_t i = first; i < end; ++i)
                std::memcpy(parts[i].to, parts[i].from, parts[i].bytes);
        });
        SDL_UnmapGPUTransferBuffer(device_, upload_);
        FX_GPU_PASS(cmd, "bvh upload");
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
        at = 0;
        for (const Write& w : writes_) {
            const SDL_GPUTransferBufferLocation src = {upload_, at};
            const SDL_GPUBufferRegion dst = {w.to ? w.to : buffer_, w.offset, w.bytes};
            SDL_UploadToGPUBuffer(copy, &src, &dst, false);
            at += w.bytes;
        }
        SDL_EndGPUCopyPass(copy);
    }
    writes_.clear();
}

}  // namespace fx
