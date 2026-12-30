// The physics' compute on the renderer's own device, through SDL_GPU: Vulkan and Metal (and D3D12, with
// FALCON_PORTABLE_PHYSICS; gpu_device_d3d12.cpp does better there).
// SDL_GPU binds buffers as a whole, and puts the barriers itself, between passes: each dispatch is a pass, and every
// part of an upload buffer (gpuWrote) a buffer of its own.
#include "gpu_device_recorded.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_falcon_timestamps.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace fxgpu {
namespace {

std::atomic<SDL_GPUDevice*> s_device{nullptr};

struct Sized
{
    SDL_GPUBuffer* buffer = nullptr;
    uint64_t size = 0;
};

struct Transfer
{
    SDL_GPUTransferBuffer* buffer = nullptr;
    uint64_t size = 0;
};

struct Run  // List::native: what a submitted list has for itself
{
    Transfer up, down;
    SDL_FalconTimestamps* times = nullptr;
    SDL_GPUFence* fence = nullptr;
    bool mapped = false, used = false;
};

class SdlGpu final : public Backend
{
public:
    explicit SdlGpu(SDL_GPUDevice* device) : device_(device) {}

    ~SdlGpu() override
    {
        for (SDL_GPUComputePipeline* p : pipelines_)
            if (p)
                SDL_ReleaseGPUComputePipeline(device_, p);
        for (std::unique_ptr<Run>& r : runs_)
        {
            if (r->up.buffer)
                SDL_ReleaseGPUTransferBuffer(device_, r->up.buffer);
            if (r->down.buffer)
                SDL_ReleaseGPUTransferBuffer(device_, r->down.buffer);
            if (r->times)
                SDL_FalconReleaseTimestamps(device_, r->times);
        }
        for (Sized& s : parts_)
            if (s.buffer)
                SDL_ReleaseGPUBuffer(device_, s.buffer);
        for (SDL_GPUBuffer* b : nothing_)
            if (b)
                SDL_ReleaseGPUBuffer(device_, b);
    }

    bool create(std::string& error)
    {
        const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device_);
        const bool msl = (formats & SDL_GPU_SHADERFORMAT_MSL) != 0;
        if (!msl && !(formats & SDL_GPU_SHADERFORMAT_SPIRV))
        {
            error = std::string("no physics shaders for ") + SDL_GetGPUDeviceDriver(device_);
            return false;
        }
        name_ = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(device_), SDL_PROP_GPU_DEVICE_NAME_STRING, "");
        name_ += name_.empty() ? SDL_GetGPUDeviceDriver(device_) : std::string(" (") + SDL_GetGPUDeviceDriver(device_) + ")";
        for (int k = 0; k < KERNEL_COUNT; ++k)
        {
            const GpuKernelCode& code = codeOf(GpuKernel(k));
            SDL_GPUComputePipelineCreateInfo info = {};
            info.code = msl ? code.msl : code.spirv;
            info.code_size = msl ? code.mslSize : code.spirvSize;
            info.entrypoint = msl ? code.mslEntry : "main";
            info.format = msl ? SDL_GPU_SHADERFORMAT_MSL : SDL_GPU_SHADERFORMAT_SPIRV;
            for (uint32_t i = 0; i < code.bufferCount; ++i)
                ++(code.buffers[i].written ? info.num_readwrite_storage_buffers : info.num_readonly_storage_buffers);
            info.num_uniform_buffers = 2;
            info.threadcount_x = code.threads;
            info.threadcount_y = info.threadcount_z = 1;
            pipelines_[k] = SDL_CreateGPUComputePipeline(device_, &info);
            if (!pipelines_[k])
            {
                error = std::string("pipeline ") + code.name + ": " + SDL_GetError();
                return false;
            }
        }
        for (SDL_GPUBuffer*& b : nothing_)
            b = makeBuffer(256);
        tick_ = SDL_FalconTimestampPeriodNs(device_);
        return true;
    }

    const char* name() const override { return name_.c_str(); }

    void submit(List& list) override
    {
        Run* run = nullptr;
        for (std::unique_ptr<Run>& r : runs_)
            run = !run && !r->used ? r.get() : run;
        if (!run)
            run = runs_.emplace_back(std::make_unique<Run>()).get();
        run->used = true;
        list.native = run;
        if (tick_ > 0.0 && !run->times)
            run->times = SDL_FalconCreateTimestamps(device_, kMostMarks + 1);
        SDL_GPUCommandBuffer* commands = SDL_AcquireGPUCommandBuffer(device_);
        if (!commands)
            return;
        const bool timed = run->times && !list.marks.empty();
        if (timed)
            SDL_FalconResetTimestamps(commands, run->times);
        upload(list, *run, commands);
        if (timed)
            SDL_FalconWriteTimestamp(commands, run->times, 0);

        uint32_t push = ~0u;
        size_t at = 0;
        if (!list.dispatches.empty() && list.params.resource)
            SDL_PushGPUComputeUniformData(commands, 0, list.params.resource->memory.get() + list.params.offset, kParamsSize);
        for (size_t m = 0; m < list.marks.size(); ++m)
        {
            for (; at < list.marks[m].end; ++at)
            {
                const Dispatch& x = list.dispatches[at];
                const GpuKernelCode& code = codeOf(x.kernel);
                SDL_GPUStorageBufferReadWriteBinding written[8] = {};
                SDL_GPUBuffer* read[8];
                uint32_t writtenCount = 0, readCount = 0;
                for (uint32_t i = 0; i < code.bufferCount; ++i)
                {
                    SDL_GPUBuffer* const b = bufferOf(list, list.parts[x.firstPart + i], i);
                    if (code.buffers[i].written)
                        written[writtenCount++].buffer = b;
                    else
                        read[readCount++] = b;
                }
                if (push != x.push)
                    SDL_PushGPUComputeUniformData(commands, 1, &list.pushes[push = x.push], sizeof(Push));
                SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, written, writtenCount);
                SDL_BindGPUComputePipeline(pass, pipelines_[x.kernel]);
                if (readCount)
                    SDL_BindGPUComputeStorageBuffers(pass, 0, read, readCount);
                if (x.args.resource)
                    SDL_DispatchGPUComputeIndirect(pass, bufferOf(list, {x.args.resource, 0}, 0), uint32_t(x.args.offset));
                else
                    SDL_DispatchGPUCompute(pass, x.groups, 1, 1);
                SDL_EndGPUComputePass(pass);
            }
            if (timed)
                SDL_FalconWriteTimestamp(commands, run->times, uint32_t(m + 1));
        }

        if (list.fetchSize)
        {
            reserve(run->down, list.fetchSize, SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD);
            SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(commands);
            for (const Fetch& f : list.fetches)
            {
                const SDL_GPUBufferRegion from = {bufferOf(list, {f.from, 0}, 0), uint32_t(f.srcOff), uint32_t((f.size + 3) & ~uint64_t(3))};
                const SDL_GPUTransferBufferLocation to = {run->down.buffer, uint32_t(f.at)};
                SDL_DownloadFromGPUBuffer(pass, &from, &to);
            }
            SDL_EndGPUCopyPass(pass);
        }
        if (timed)
            SDL_FalconResolveTimestamps(commands, run->times, uint32_t(list.marks.size() + 1));
        run->fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    }

    bool wait(List& list) override
    {
        Run& run = *static_cast<Run*>(list.native);
        if (!run.fence || !SDL_WaitForGPUFences(device_, true, &run.fence, 1))
            return false;
        if (list.fetchSize)
        {
            list.fetched = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(device_, run.down.buffer, false));
            if (!list.fetched)
                return false;
            run.mapped = true;
        }
        Uint64 ticks[kMostMarks + 1];
        if (run.times && !list.marks.empty() && SDL_FalconReadTimestamps(device_, run.times, uint32_t(list.marks.size() + 1), ticks))
            for (size_t i = 0; i < list.marks.size(); ++i)
                list.markMs[i] = ticks[i + 1] > ticks[i] ? float(double(ticks[i + 1] - ticks[i]) * tick_ * 1e-6) : 0.0f;
        return true;
    }

    void done(List& list) override
    {
        Run& run = *static_cast<Run*>(list.native);
        if (run.mapped)
            SDL_UnmapGPUTransferBuffer(device_, run.down.buffer);
        SDL_ReleaseGPUFence(device_, run.fence);
        run.fence = nullptr;
        run.mapped = run.used = false;
    }

    void free(std::unique_ptr<Resource> resource) override
    {
        if (resource->native)
            SDL_ReleaseGPUBuffer(device_, static_cast<SDL_GPUBuffer*>(resource->native));
    }

private:
    SDL_GPUBuffer* makeBuffer(uint64_t size)
    {
        SDL_GPUBufferCreateInfo info = {};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_INDIRECT;
        info.size = uint32_t(size);
        return SDL_CreateGPUBuffer(device_, &info);
    }

    void reserve(Transfer& t, uint64_t size, SDL_GPUTransferBufferUsage usage)
    {
        if (t.size >= size)
            return;
        if (t.buffer)
            SDL_ReleaseGPUTransferBuffer(device_, t.buffer);
        SDL_GPUTransferBufferCreateInfo info = {};
        info.usage = usage;
        info.size = uint32_t(size + size / 2);
        t.buffer = SDL_CreateGPUTransferBuffer(device_, &info);
        t.size = info.size;
    }

    static bool ofParams(const List& list, const Write& w) { return w.to.resource == list.params.resource; }

    SDL_GPUBuffer* bufferOf(const List& list, const Part& part, uint32_t slot)
    {
        if (part.resource && part.resource->kind != GPU_UPLOAD)
        {
            if (!part.resource->native)
                part.resource->native = part.resource->shared = makeBuffer(part.resource->size);
            return static_cast<SDL_GPUBuffer*>(part.resource->native);
        }
        for (size_t i = 0; part.resource && i < list.writes.size(); ++i)
            if (list.writes[i].to.resource == part.resource && list.writes[i].to.offset == part.offset)
                return parts_[i].buffer;
        return nothing_[slot];
    }

    void upload(List& list, Run& run, SDL_GPUCommandBuffer* commands)
    {
        uint64_t size = 0;
        for (const Write& w : list.writes)
            size += ofParams(list, w) ? 0 : (w.size + 15) & ~uint64_t(15);
        if (size == 0 && list.copies.empty())
            return;
        parts_.resize(std::max(parts_.size(), list.writes.size()));
        uint8_t* to = nullptr;
        if (size)
        {
            reserve(run.up, size, SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD);
            to = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(device_, run.up.buffer, false));
        }
        SDL_GPUCopyPass* pass = SDL_BeginGPUCopyPass(commands);
        for (const Copy& c : list.copies)
        {
            const SDL_GPUBufferLocation from = {bufferOf(list, {c.from, 0}, 0), uint32_t(c.srcOff)}, into = {bufferOf(list, {c.to, 0}, 0), uint32_t(c.dstOff)};
            SDL_CopyGPUBufferToBuffer(pass, &from, &into, uint32_t(c.size), false);
        }
        uint64_t at = 0;
        for (size_t i = 0; to && i < list.writes.size(); ++i)
        {
            const Write& w = list.writes[i];
            if (ofParams(list, w))
                continue;
            Sized& part = parts_[i];
            if (part.size < w.size)
            {
                if (part.buffer)
                    SDL_ReleaseGPUBuffer(device_, part.buffer);  // (when those that use it are done)
                part.size = std::max<uint64_t>(w.size + w.size / 2, 4096) & ~uint64_t(3);
                part.buffer = makeBuffer(part.size);
            }
            memcpy(to + at, w.to.resource->memory.get() + w.to.offset, w.size);
            const SDL_GPUTransferBufferLocation from = {run.up.buffer, uint32_t(at)};
            const SDL_GPUBufferRegion into = {part.buffer, 0, uint32_t(w.size)};
            SDL_UploadToGPUBuffer(pass, &from, &into, false);
            at += (w.size + 15) & ~uint64_t(15);
        }
        SDL_EndGPUCopyPass(pass);
        if (to)
            SDL_UnmapGPUTransferBuffer(device_, run.up.buffer);
    }

    SDL_GPUDevice* device_;
    std::string name_;
    double tick_ = 0.0;
    SDL_GPUComputePipeline* pipelines_[KERNEL_COUNT] = {};
    SDL_GPUBuffer* nothing_[16] = {};
    std::vector<Sized> parts_;  // by the number of the write in its list
    std::vector<std::unique_ptr<Run>> runs_;
};

}  // namespace

std::unique_ptr<Backend> makeBackend(char* error, int errorCapacity)
{
    SDL_GPUDevice* const device = s_device.load();
    std::string why = "no renderer to share its device";
    if (device)
    {
        auto made = std::make_unique<SdlGpu>(device);
        if (made->create(why))
            return made;
    }
    snprintf(error, size_t(errorCapacity), "%s", why.c_str());
    return nullptr;
}

}  // namespace fxgpu

void gpuUseDeviceOf(void* sdlDevice)
{
    fxgpu::s_device.store(static_cast<SDL_GPUDevice*>(sdlDevice));
}

void gpuYield(float) {}
void gpuWakeYielding(void) {}
