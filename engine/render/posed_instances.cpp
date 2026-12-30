#include "render/posed_instances.h"

#include "assets/scene_pak.h"
#include "core/log.h"
#include "core/parallel.h"
#include "core/profile.h"
#include "gpu/device.h"
#include "gpu/gpu_memory.h"
#include "gpu/gpu_profiler.h"
#include "render/virtual_shadow_map.h"

#include "pose_instances.shader.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

namespace fx {

namespace {

uint32_t snorm16(float f)
{
    const float v = std::clamp(f, -1.0f, 1.0f) * 32767.0f;
    return uint32_t(int32_t(v + std::copysign(0.5f, v))) & 0xffffu;
}

struct PoseUniforms {
    uint32_t count;
    float alpha;
    uint32_t dynamic;  // the moving casters' flag, when the shadow map has a layer for them
    uint32_t pad;
};

}  // namespace

void packTurn(const float q[4], uint32_t out[2])
{
    out[0] = snorm16(q[0]) | snorm16(q[1]) << 16;
    out[1] = snorm16(q[2]) | snorm16(q[3]) << 16;
}

void posedTransform(const PosedInstance& p, float world[3][4])
{
    const auto unit = [](uint32_t v) { return float(int16_t(v & 0xffffu)) / 32767.0f; };
    float q[4] = {unit(p.toTurn[0]), unit(p.toTurn[0] >> 16), unit(p.toTurn[1]), unit(p.toTurn[1] >> 16)};
    const float n = 1.0f / std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    const float x = q[0] * n, y = q[1] * n, z = q[2] * n, w = q[3] * n;
    const float turn[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
                              {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
                              {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c)
            world[r][c] = turn[r][c] * p.scale[c];
        world[r][3] = p.to[r];
    }
}

bool PosedInstances::init(const GpuDevice& gpu, const ScenePak& pak)
{
    device_ = gpu.get();
    pak_ = &pak;
    pass_ = gpu.createComputePipeline(shaders::pose_instances_cs_pose);
    advance_ = gpu.createComputePipeline(shaders::pose_instances_cs_advance);
    patch_ = gpu.createComputePipeline(shaders::pose_instances_cs_patch);
    return pass_ && advance_ && patch_;
}

void PosedInstances::shutdown()
{
    if (!device_)
        return;
    for (SDL_GPUComputePipeline* p : {pass_, advance_, patch_})
        SDL_ReleaseGPUComputePipeline(device_, p);
    gpumem::releaseBuffer(device_, poses_);
    gpumem::releaseBuffer(device_, patches_);
    gpumem::releaseBuffer(device_, spheres_);
    gpumem::releaseTransferBuffer(device_, upload_);
    *this = PosedInstances{};
}

void PosedInstances::setCasters(uint32_t most, float3 eye)
{
    constexpr float kEyeMoved = 0.25f;
    if (!step_ || (chosenRevision_ == step_->revision && length(eye - chosenFrom_) < kEyeMoved))
        return;
    if (step_->results && step_->items.size() > 16384)
        return;
    FX_ZONE_CAT("PosedInstances::setCasters", Rendering);
    chosenRevision_ = step_->revision;
    chosenFrom_ = eye;
    ++chosen_;
    // One casting already counts as a tenth nearer: at the edge of the pool, where they pass each other all
    // the time, shadows would flicker on and off.
    constexpr float kStay = 0.9f * 0.9f;
    const std::vector<PosedInstance>& items = step_->items;
    const uint32_t count = uint32_t(items.size());
    uint32_t slots = uint32_t(casting_.size());
    for (const PosedInstance& p : items)
        if (p.slot != PosedStep::kNoSlot && p.slot >= slots)
            slots = p.slot + p.slot / 2 + 1;
    casting_.resize(slots, 0);
    distances_.resize(count);
    // The pool's edge lies about where it did: only those within twice that are put in order, unless they are too few.
    const float guess = limit_ < 1e30f ? limit_ * 2.0f : FLT_MAX;
    constexpr uint32_t kBlock = 4096;
    near_.resize((count + kBlock - 1) / kBlock);
    jobs::forRanges(uint32_t(near_.size()), 1, [&](uint32_t first, uint32_t end) {
        for (uint32_t block = first; block < end; ++block) {
            near_[block].clear();
            for (uint32_t i = block * kBlock; i < std::min((block + 1) * kBlock, count); ++i) {
                const PosedInstance& p = items[i];
                distances_[i] = FLT_MAX;
                if (p.slot == PosedStep::kNoSlot)
                    continue;
                const float x = p.to[0] - eye.x, y = p.to[1] - eye.y, z = p.to[2] - eye.z;
                distances_[i] = (x * x + y * y + z * z) * (casting_[p.slot] ? kStay : 1.0f);
                if (distances_[i] < guess)
                    near_[block].push_back(i);
            }
        }
    });
    for (const uint32_t s : casters_)
        casting_[s] = 0;
    casters_.clear();
    float limit = FLT_MAX;
    size_t within = 0;
    for (const std::vector<uint32_t>& some : near_)
        within += some.size();
    if (most < items.size()) {
        const bool enough = within > most;
        sorted_.clear();
        if (enough)
            for (const std::vector<uint32_t>& some : near_)
                for (const uint32_t i : some)
                    sorted_.push_back(distances_[i]);
        else
            sorted_ = distances_;
        std::nth_element(sorted_.begin(), sorted_.begin() + most, sorted_.end());
        limit = sorted_[most];
    }
    limit_ = limit;
    const auto take = [&](uint32_t i) {
        if (distances_[i] < limit) {
            casting_[items[i].slot] = 1;
            casters_.push_back(items[i].slot);
        }
    };
    if (limit <= guess)
        for (const std::vector<uint32_t>& some : near_)
            for (const uint32_t i : some)
                take(i);
    else
        for (uint32_t i = 0; i < count; ++i)
            take(i);
}

bool PosedInstances::reserve(uint32_t count)
{
    if (count <= capacity_)
        return true;
    gpumem::releaseBuffer(device_, poses_);
    gpumem::releaseBuffer(device_, patches_);
    gpumem::releaseBuffer(device_, spheres_);
    gpumem::releaseTransferBuffer(device_, upload_);
    capacity_ = std::max(1024u, count + count / 2);
    SDL_GPUBufferCreateInfo b = {SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                                 capacity_ * uint32_t(sizeof(PosedInstance)), 0};
    poses_ = gpumem::createBuffer("Renderer", device_, &b);
    b = {SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, (capacity_ / 2 + 1) * 68, 0};
    patches_ = gpumem::createBuffer("Renderer", device_, &b);
    b = {SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, capacity_ * 16, 0};
    spheres_ = gpumem::createBuffer("Shadows", device_, &b);
    const SDL_GPUTransferBufferCreateInfo t = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, capacity_ * uint32_t(sizeof(PosedInstance)), 0};
    upload_ = gpumem::createTransferBuffer("Renderer", device_, &t, "posed instances upload");
    if (!poses_ || !patches_ || !spheres_ || !upload_) {
        FX_ERROR("posed instances: %s", SDL_GetError());
        capacity_ = 0;
        return false;
    }
    gpumem::setBufferName(device_, poses_, "posed instances");
    gpumem::setBufferName(device_, patches_, "posed instances that changed");
    gpumem::setBufferName(device_, spheres_, "posed instances' bounds");
    uploaded_ = taken_ = 0;
    return true;
}

// The items poses_ has wrong (stale_): those physics says, from its `from`th on, and those that cast a shadow now
// and didn't, or the other way round.
void PosedInstances::gather(uint32_t from)
{
    const uint32_t n = count();
    constexpr uint32_t kBlock = 4096;
    stale_.resize(1 + (n + kBlock - 1) / kBlock);
    stale_[0].clear();
    uploadedCasts_.resize(n, 0);
    for (size_t c = from; c < step_->changed.size(); ++c)
        if (const uint32_t i = step_->changed[c]; i < n) {
            stale_[0].push_back(i);
            uploadedCasts_[i] = casts(step_->items[i]);
        }
    jobs::forRanges(uint32_t(stale_.size()) - 1, 1, [&](uint32_t first, uint32_t end) {
        for (uint32_t block = first; block < end; ++block) {
            std::vector<uint32_t>& stale = stale_[block + 1];
            stale.clear();
            for (uint32_t i = block * kBlock; i < std::min((block + 1) * kBlock, n); ++i)
                if (const uint8_t now = casts(step_->items[i]); now != uploadedCasts_[i]) {
                    uploadedCasts_[i] = now;
                    stale.push_back(i);
                }
        }
    });
}

bool PosedInstances::upload(SDL_GPUCommandBuffer* cmd)
{
    const uint32_t n = count();
    const bool next = taken_ && step_->step == taken_ + 1 && step_->results;
    bool some = next || (taken_ && step_->step == taken_);
    uint32_t patches = 0;
    if (some) {
        gather(next ? 0 : uint32_t(changedSeen_));
        for (const std::vector<uint32_t>& stale : stale_)
            patches += uint32_t(stale.size());
        some = patches <= n / 2;
    }
    struct Patch {
        uint32_t item;
        PosedInstance now;
    };
    static_assert(sizeof(Patch) == 68);
    if (!some || patches) {
        void* const mapped = SDL_MapGPUTransferBuffer(device_, upload_, true);
        if (!mapped) {
            taken_ = 0;
            return false;
        }
        const auto put = [&](uint32_t i, PosedInstance& out) {
            PosedInstance p = step_->items[i];
            p.casts = casts(p);
            out = p;
        };
        if (some) {
            auto* out = static_cast<Patch*>(mapped);
            for (const std::vector<uint32_t>& stale : stale_)
                for (const uint32_t i : stale) {
                    out->item = i;
                    put(i, out->now);
                    ++out;
                }
        } else {
            uploadedCasts_.resize(n);
            jobs::forRanges(n, 2048, [&](uint32_t first, uint32_t end) {
                for (uint32_t i = first; i < end; ++i) {
                    put(i, static_cast<PosedInstance*>(mapped)[i]);
                    uploadedCasts_[i] = casts(step_->items[i]);
                }
            });
        }
        SDL_UnmapGPUTransferBuffer(device_, upload_);
        FX_GPU_PASS(cmd, "poses upload");
        SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
        const SDL_GPUTransferBufferLocation src = {upload_, 0};
        const SDL_GPUBufferRegion dst = {some ? patches_ : poses_, 0, uint32_t(some ? patches * sizeof(Patch) : n * sizeof(PosedInstance))};
        SDL_UploadToGPUBuffer(copy, &src, &dst, true);
        SDL_EndGPUCopyPass(copy);
    }
    const auto run = [&](SDL_GPUComputePipeline* pipeline, SDL_GPUBuffer* from, uint32_t items) {
        const PoseUniforms u = {items, 0.0f, 0, 0};
        SDL_PushGPUComputeUniformData(cmd, 0, &u, sizeof(u));
        const SDL_GPUStorageBufferReadWriteBinding rw = {poses_, false};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &rw, 1);
        SDL_BindGPUComputePipeline(pass, pipeline);
        SDL_BindGPUComputeStorageBuffers(pass, 0, &from, 1);
        SDL_DispatchGPUCompute(pass, (items + 63) / 64, 1, 1);
        SDL_EndGPUComputePass(pass);
    };
    if (some && next) {
        FX_GPU_PASS(cmd, "poses advance");
        run(advance_, step_->results, n);
    }
    if (some && patches) {
        FX_GPU_PASS(cmd, "poses patch");
        run(patch_, patches_, patches);
    }
    taken_ = step_->step;
    changedSeen_ = step_->changed.size();
    uploaded_ = step_->revision;
    uploadedChoice_ = chosen_;
    return true;
}

void PosedInstances::record(SDL_GPUCommandBuffer* cmd, SDL_GPUBuffer* previous, VirtualShadowMap& vsm)
{
    const uint32_t n = count();
    if (!n || !pass_ || !reserve(n))
        return;
    FX_ZONE_CAT("PosedInstances::record", Rendering);
    // Nothing new (paused): once more, so that last frame's rows are this frame's, then no more.
    drawnFor_ = moved() ? 0 : drawnFor_ + 1;
    drawnRevision_ = step_->revision;
    drawnAlpha_ = alpha_;
    if (drawnFor_ > 1)
        return;
    FX_GPU_SECTION(cmd, "Uploads");
    if ((uploaded_ != step_->revision || uploadedChoice_ != chosen_) && !upload(cmd))
        return;
    FX_GPU_PASS(cmd, "pose instances");
    const PoseUniforms u = {n, alpha_, vsm.movingCasters() ? uint32_t(fpak::kInstanceDynamic) : 0u, 0};
    SDL_PushGPUComputeUniformData(cmd, 0, &u, sizeof(u));
    const SDL_GPUStorageBufferReadWriteBinding rw[3] = {{pak_->sceneBuffer(), false}, {previous, false}, {spheres_, true}};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, rw, 3);
    SDL_BindGPUComputePipeline(pass, pass_);
    SDL_BindGPUComputeStorageBuffers(pass, 0, &poses_, 1);
    SDL_DispatchGPUCompute(pass, (n + 63) / 64, 1, 1);
    SDL_EndGPUComputePass(pass);
    vsm.setPosedInvalidations(spheres_, n);
}

}  // namespace fx
