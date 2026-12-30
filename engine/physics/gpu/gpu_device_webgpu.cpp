// The physics' compute in a browser: WebGPU, on the renderer's device.
// Its calls have to come from the page's main thread, and what they promise is kept only when that thread is given back to
// the browser. A step's own thread records, and hands each list over (onMain); it sleeps until the results are here.
// When the main thread itself waits, it goes on giving itself back (gpuYield).
#include "gpu_device_recorded.h"

#include <SDL3/SDL.h>
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <webgpu/webgpu.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>

// Gives the main thread back to the browser until falconWake, or for so long.
EM_ASYNC_JS(void, falconSleep, (double ms), {
    await new Promise((resolve) => {
        const timer = setTimeout(resolve, ms);
        Module.falconWoken = () => { clearTimeout(timer); resolve(); };
    });
});
EM_JS(void, falconWake, (), {
    if (Module.falconWoken) Module.falconWoken();
});

extern "C" void* SDL_FalconWebGPUBuffer(SDL_GPUBuffer* buffer);  // (cmake/patches/sdl3-falcon-webgpu.patch)

namespace fxgpu {
namespace {

std::atomic<SDL_GPUDevice*> s_device{nullptr};

// --- the main thread ---

std::mutex s_mutex;
std::deque<std::function<void()>> s_tasks;

// Whether there were any.
bool runTasks()
{
    static bool running = false;  // (a lock that the main thread waits for lets it do such work meanwhile)
    if (running)
        return false;
    running = true;
    bool any = false;
    for (;;)
    {
        std::function<void()> task;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            if (s_tasks.empty())
                break;
            task = std::move(s_tasks.front());
            s_tasks.pop_front();
        }
        task();
        any = true;
    }
    running = false;
    return any;
}

void onMain(std::function<void()> task)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_tasks.push_back(std::move(task));
    }
    if (emscripten_is_main_browser_thread())
        runTasks();
    else
        emscripten_proxy_async(emscripten_proxy_get_system_queue(), emscripten_main_runtime_thread_id(),
                               [](void*) {
                                   runTasks();
                                   falconWake();
                               },
                               nullptr);
}

// (std::atomic's own wait sleeps for up to 8 ms at a time here, and looks)
using Flag = std::atomic<uint32_t>;

void waitFor(Flag& done)
{
    if (!emscripten_is_main_browser_thread())
        while (!done.load())
            emscripten_futex_wait(&done, 0, INFINITY);
    else
        while (!done.load())
        {
            if (!runTasks())
                falconSleep(100.0);
        }
}

void tell(Flag& done)
{
    done.store(1);
    emscripten_futex_wake(&done, INT_MAX);
    falconWake();  // (this is the main thread)
}

// ---

constexpr uint64_t kPushStride = 256;  // (what a uniform's offset is a multiple of)

struct Staging
{
    WGPUBuffer buffer = nullptr;
    uint64_t size = 0;
    std::vector<uint8_t> bytes;  // what was in it
    std::atomic<bool> used{false};
};

struct Pending  // List::native
{
    Flag done{0};
    bool ok = false;
    Staging* staging = nullptr;
    uint64_t size = 0;  // of what is mapped
    size_t marks = 0;
};

struct KernelState
{
    WGPUComputePipeline pipeline = nullptr;
    WGPUBindGroupLayout layout = nullptr;
    // The bind groups made last, by what they bind.
    struct Group
    {
        std::vector<uint64_t> key;
        WGPUBindGroup group = nullptr;
        uint64_t used = 0;
    };
    std::vector<Group> groups;
};

// Everything in it is the main thread's.
struct Gpu
{
    WGPUDevice device = nullptr;
    WGPUQueue queue = nullptr;
    std::string name, error;
    KernelState kernels[KERNEL_COUNT];
    WGPUBindGroupLayout uniformLayout = nullptr;
    WGPUBuffer pushes = nullptr;
    uint64_t pushesSize = 0;
    WGPUBindGroup uniforms = nullptr;
    uint32_t uniformsOf = 0;  // (the parameters' resource)
    WGPUBuffer nothing[32] = {};  // for a slot that nothing is bound to, each its own
    WGPUQuerySet times = nullptr;
    WGPUBuffer timesOut = nullptr;
    std::vector<uint8_t> pushBytes;
    std::vector<std::unique_ptr<Staging>> staging;
    uint64_t lists = 0;
    int compiling = 0;
    Flag ready{0};
};

WGPUBuffer makeBuffer(Gpu& g, uint64_t size, WGPUBufferUsage usage)
{
    WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    desc.size = size;
    desc.usage = usage;
    return wgpuDeviceCreateBuffer(g.device, &desc);
}

WGPUBuffer bufferOf(Gpu& g, Resource* r)
{
    // (the renderer may want to read it: gpuShare)
    if (!r->native && (r->kind == GPU_READBACK || r->kind == GPU_SHARED))
    {
        SDL_GPUBufferCreateInfo info = {};
        info.usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
        info.size = uint32_t(r->size);
        SDL_GPUBuffer* const made = SDL_CreateGPUBuffer(s_device.load(), &info);
        r->shared = made;
        r->native = made ? SDL_FalconWebGPUBuffer(made) : nullptr;
    }
    if (!r->native)
    {
        WGPUBufferUsage usage = WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
        usage |= r->kind == GPU_UPLOAD ? WGPUBufferUsage_Uniform : WGPUBufferUsage_CopySrc | WGPUBufferUsage_Indirect;
        r->native = makeBuffer(g, r->size, usage);
    }
    return static_cast<WGPUBuffer>(r->native);
}

void create(Gpu& g)
{
    SDL_GPUDevice* sdl = s_device.load();
    g.device = sdl ? static_cast<WGPUDevice>(SDL_GetPointerProperty(SDL_GetGPUDeviceProperties(sdl), "SDL.gpu.device.webgpu.device", nullptr)) : nullptr;
    if (!g.device)
    {
        g.error = "no WebGPU device";
        return tell(g.ready);
    }
    wgpuDeviceAddRef(g.device);
    g.queue = wgpuDeviceGetQueue(g.device);
    g.name = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(sdl), SDL_PROP_GPU_DEVICE_NAME_STRING, "");
    g.name = g.name.empty() ? "WebGPU" : g.name + " (WebGPU)";

    uint32_t most = 0;
    for (int k = 0; k < KERNEL_COUNT; ++k)
        most = std::max(most, codeOf(GpuKernel(k)).bufferCount);
    WGPULimits limits = WGPU_LIMITS_INIT;
    wgpuDeviceGetLimits(g.device, &limits);
    if (limits.maxStorageBuffersPerShaderStage < most)
    {
        g.error = "a shader may have " + std::to_string(limits.maxStorageBuffersPerShaderStage) + " storage buffers here, and " + std::to_string(most) +
                  " are needed";
        return tell(g.ready);
    }

    WGPUBindGroupLayoutEntry uniforms[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT, WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
    for (uint32_t i = 0; i < 2; ++i)
    {
        uniforms[i].binding = i;
        uniforms[i].visibility = WGPUShaderStage_Compute;
        uniforms[i].buffer.type = WGPUBufferBindingType_Uniform;
        uniforms[i].buffer.hasDynamicOffset = true;
        uniforms[i].buffer.minBindingSize = i == 0 ? kParamsSize : sizeof(Push);
    }
    WGPUBindGroupLayoutDescriptor uniformDesc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    uniformDesc.entryCount = 2;
    uniformDesc.entries = uniforms;
    g.uniformLayout = wgpuDeviceCreateBindGroupLayout(g.device, &uniformDesc);
    for (WGPUBuffer& b : g.nothing)
        b = makeBuffer(g, 256, WGPUBufferUsage_Storage);
    if (wgpuDeviceHasFeature(g.device, WGPUFeatureName_TimestampQuery))
    {
        WGPUQuerySetDescriptor queries = WGPU_QUERY_SET_DESCRIPTOR_INIT;
        queries.type = WGPUQueryType_Timestamp;
        queries.count = 2 * kMostMarks;
        g.times = wgpuDeviceCreateQuerySet(g.device, &queries);
        g.timesOut = makeBuffer(g, queries.count * 8, WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc);
    }

    g.compiling = KERNEL_COUNT;
    for (int k = 0; k < KERNEL_COUNT; ++k)
    {
        const GpuKernelCode& code = codeOf(GpuKernel(k));
        WGPUBindGroupLayoutEntry entries[16];
        for (uint32_t i = 0; i < code.bufferCount; ++i)
        {
            entries[i] = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
            entries[i].binding = code.buffers[i].slot;
            entries[i].visibility = WGPUShaderStage_Compute;
            entries[i].buffer.type = code.buffers[i].written ? WGPUBufferBindingType_Storage : WGPUBufferBindingType_ReadOnlyStorage;
        }
        WGPUBindGroupLayoutDescriptor layoutDesc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
        layoutDesc.entryCount = code.bufferCount;
        layoutDesc.entries = entries;
        g.kernels[k].layout = wgpuDeviceCreateBindGroupLayout(g.device, &layoutDesc);
        const WGPUBindGroupLayout groups[2] = {g.kernels[k].layout, g.uniformLayout};
        WGPUPipelineLayoutDescriptor pipelineLayout = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
        pipelineLayout.bindGroupLayoutCount = 2;
        pipelineLayout.bindGroupLayouts = groups;
        WGPUPipelineLayout layout = wgpuDeviceCreatePipelineLayout(g.device, &pipelineLayout);

        WGPUShaderSourceWGSL source = WGPU_SHADER_SOURCE_WGSL_INIT;
        source.code = {reinterpret_cast<const char*>(code.wgsl), WGPU_STRLEN};
        WGPUShaderModuleDescriptor moduleDesc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
        moduleDesc.nextInChain = &source.chain;
        WGPUShaderModule shader = wgpuDeviceCreateShaderModule(g.device, &moduleDesc);

        WGPUComputePipelineDescriptor desc = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
        desc.label = {code.name, WGPU_STRLEN};
        desc.layout = layout;
        desc.compute.module = shader;
        desc.compute.entryPoint = {code.name, WGPU_STRLEN};
        WGPUCreateComputePipelineAsyncCallbackInfo made = WGPU_CREATE_COMPUTE_PIPELINE_ASYNC_CALLBACK_INFO_INIT;
        made.mode = WGPUCallbackMode_AllowSpontaneous;
        made.userdata1 = &g;
        made.userdata2 = &g.kernels[k];
        made.callback = [](WGPUCreatePipelineAsyncStatus status, WGPUComputePipeline pipeline, WGPUStringView message, void* gpu, void* kernel) {
            Gpu& all = *static_cast<Gpu*>(gpu);
            if (status == WGPUCreatePipelineAsyncStatus_Success)
                static_cast<KernelState*>(kernel)->pipeline = pipeline;
            else if (all.error.empty())
                all.error = "pipeline: " + std::string(message.data ? message.data : "", message.data ? std::min<size_t>(message.length, 200) : 0);
            if (--all.compiling == 0)
                tell(all.ready);
        };
        wgpuDeviceCreateComputePipelineAsync(g.device, &desc, made);
        wgpuShaderModuleRelease(shader);
        wgpuPipelineLayoutRelease(layout);
    }
}

void forgetGroups(Gpu& g)
{
    for (KernelState& k : g.kernels)
    {
        for (KernelState::Group& group : k.groups)
            wgpuBindGroupRelease(group.group);
        k.groups.clear();
    }
    if (g.uniforms)
        wgpuBindGroupRelease(g.uniforms);
    g.uniforms = nullptr;
}

void destroy(Gpu* g)
{
    if (g->device)
    {
        forgetGroups(*g);
        for (KernelState& k : g->kernels)
        {
            if (k.pipeline)
                wgpuComputePipelineRelease(k.pipeline);
            if (k.layout)
                wgpuBindGroupLayoutRelease(k.layout);
        }
        const auto drop = [](WGPUBuffer b) {
            if (b)
                wgpuBufferDestroy(b), wgpuBufferRelease(b);
        };
        for (WGPUBuffer b : g->nothing)
            drop(b);
        for (std::unique_ptr<Staging>& s : g->staging)
            drop(s->buffer);
        drop(g->pushes);
        drop(g->timesOut);
        if (g->times)
            wgpuQuerySetRelease(g->times);
        if (g->uniformLayout)
            wgpuBindGroupLayoutRelease(g->uniformLayout);
        wgpuQueueRelease(g->queue);
        wgpuDeviceRelease(g->device);
    }
    delete g;
}

WGPUBindGroup groupFor(Gpu& g, GpuKernel kernel, const Part* parts)
{
    KernelState& state = g.kernels[kernel];
    const GpuKernelCode& code = codeOf(kernel);
    static std::vector<uint64_t> key;
    key.clear();
    for (uint32_t i = 0; i < code.bufferCount; ++i)
    {
        key.push_back(parts[i].resource ? parts[i].resource->id : 0);
        key.push_back(parts[i].offset);
    }
    KernelState::Group* oldest = nullptr;
    for (KernelState::Group& group : state.groups)
    {
        if (group.key == key)
        {
            group.used = g.lists;
            return group.group;
        }
        if (!oldest || group.used < oldest->used)
            oldest = &group;
    }
    WGPUBindGroupEntry entries[16];
    for (uint32_t i = 0; i < code.bufferCount; ++i)
    {
        entries[i] = WGPU_BIND_GROUP_ENTRY_INIT;
        entries[i].binding = code.buffers[i].slot;
        entries[i].buffer = parts[i].resource ? bufferOf(g, parts[i].resource) : g.nothing[i];
        entries[i].offset = parts[i].resource ? parts[i].offset : 0;
        entries[i].size = WGPU_WHOLE_SIZE;
    }
    WGPUBindGroupDescriptor desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    desc.layout = state.layout;
    desc.entryCount = code.bufferCount;
    desc.entries = entries;
    WGPUBindGroup made = wgpuDeviceCreateBindGroup(g.device, &desc);
    if (state.groups.size() < 8 || oldest->used == g.lists)
    {
        state.groups.push_back({key, made, g.lists});
        return made;
    }
    wgpuBindGroupRelease(oldest->group);
    *oldest = {key, made, g.lists};
    return made;
}

Staging* stagingOf(Gpu& g, uint64_t size)
{
    Staging* found = nullptr;
    for (std::unique_ptr<Staging>& s : g.staging)
        if (!s->used && (!found || s->size > found->size))
            found = s.get();
    if (!found)
        found = g.staging.emplace_back(std::make_unique<Staging>()).get();
    if (found->size < size)
    {
        if (found->buffer)
            wgpuBufferDestroy(found->buffer), wgpuBufferRelease(found->buffer);
        found->size = (size + size / 4 + 65535) & ~uint64_t(65535);
        found->buffer = makeBuffer(g, found->size, WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst);
    }
    found->used = true;
    return found;
}

void finish(Pending& p, bool ok)
{
    p.ok = ok;
    if (ok && p.size > 0)
    {
        if (p.staging->bytes.size() < p.size)
            p.staging->bytes.resize(p.staging->size);
        p.ok = wgpuBufferReadMappedRange(p.staging->buffer, 0, p.staging->bytes.data(), p.size) == WGPUStatus_Success;
        wgpuBufferUnmap(p.staging->buffer);
    }
    tell(p.done);
}

void run(Gpu& g, List& list, Pending& p)
{
    ++g.lists;
    WGPUCommandEncoder encoder = wgpuDeviceCreateCommandEncoder(g.device, nullptr);
    for (const Copy& c : list.copies)
        wgpuCommandEncoderCopyBufferToBuffer(encoder, bufferOf(g, c.from), c.srcOff, bufferOf(g, c.to), c.dstOff, c.size);
    for (const Write& w : list.writes)
        wgpuQueueWriteBuffer(g.queue, bufferOf(g, w.to.resource), w.to.offset, w.to.resource->memory.get() + w.to.offset, w.size);

    const bool timed = g.times && !list.marks.empty();
    if (!list.dispatches.empty())
    {
        g.pushBytes.resize(list.pushes.size() * kPushStride);
        for (size_t i = 0; i < list.pushes.size(); ++i)
            memcpy(g.pushBytes.data() + i * kPushStride, &list.pushes[i], sizeof(Push));
        if (g.pushesSize < g.pushBytes.size())
        {
            if (g.pushes)
                wgpuBufferRelease(g.pushes);
            g.pushesSize = 2 * g.pushBytes.size();
            g.pushes = makeBuffer(g, g.pushesSize, WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
            g.uniformsOf = 0;
        }
        wgpuQueueWriteBuffer(g.queue, g.pushes, 0, g.pushBytes.data(), g.pushBytes.size());
        if (!g.uniforms || g.uniformsOf != list.params.resource->id)
        {
            if (g.uniforms)
                wgpuBindGroupRelease(g.uniforms);
            WGPUBindGroupEntry entries[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
            entries[0].buffer = bufferOf(g, list.params.resource);
            entries[0].size = kParamsSize;
            entries[1].binding = 1;
            entries[1].buffer = g.pushes;
            entries[1].size = sizeof(Push);
            WGPUBindGroupDescriptor desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
            desc.layout = g.uniformLayout;
            desc.entryCount = 2;
            desc.entries = entries;
            g.uniforms = wgpuDeviceCreateBindGroup(g.device, &desc);
            g.uniformsOf = list.params.resource->id;
        }

        // (a pass for each mark: a pass is what can be timed)
        size_t at = 0;
        for (size_t m = 0; m < list.marks.size(); ++m)
        {
            WGPUComputePassDescriptor desc = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
            WGPUPassTimestampWrites times = WGPU_PASS_TIMESTAMP_WRITES_INIT;
            desc.label = {list.marks[m].name, WGPU_STRLEN};
            if (timed)
            {
                times.querySet = g.times;
                times.beginningOfPassWriteIndex = uint32_t(2 * m);
                times.endOfPassWriteIndex = uint32_t(2 * m + 1);
                desc.timestampWrites = &times;
            }
            WGPUComputePassEncoder pass = wgpuCommandEncoderBeginComputePass(encoder, &desc);
            int kernel = -1;
            uint32_t push = ~0u;
            WGPUBindGroup group = nullptr;
            for (; at < list.marks[m].end; ++at)
            {
                const Dispatch& x = list.dispatches[at];
                if (kernel != int(x.kernel))
                    wgpuComputePassEncoderSetPipeline(pass, g.kernels[x.kernel].pipeline);
                kernel = int(x.kernel);
                if (WGPUBindGroup wanted = groupFor(g, x.kernel, list.parts.data() + x.firstPart); wanted != group)
                    wgpuComputePassEncoderSetBindGroup(pass, 0, group = wanted, 0, nullptr);
                if (push != x.push)
                {
                    const uint32_t offsets[2] = {uint32_t(list.params.offset), uint32_t(x.push * kPushStride)};
                    wgpuComputePassEncoderSetBindGroup(pass, 1, g.uniforms, 2, offsets);
                    push = x.push;
                }
                if (x.args.resource)
                    wgpuComputePassEncoderDispatchWorkgroupsIndirect(pass, bufferOf(g, x.args.resource), x.args.offset);
                else
                    wgpuComputePassEncoderDispatchWorkgroups(pass, x.groups, 1, 1);
            }
            wgpuComputePassEncoderEnd(pass);
            wgpuComputePassEncoderRelease(pass);
        }
    }

    p.marks = timed ? list.marks.size() : 0;
    p.size = list.fetchSize + p.marks * 16;
    p.staging = stagingOf(g, std::max<uint64_t>(p.size, 16));
    for (const Fetch& f : list.fetches)
        wgpuCommandEncoderCopyBufferToBuffer(encoder, bufferOf(g, f.from), f.srcOff, p.staging->buffer, f.at, (f.size + 3) & ~uint64_t(3));
    if (timed)
    {
        wgpuCommandEncoderResolveQuerySet(encoder, g.times, 0, uint32_t(2 * p.marks), g.timesOut, 0);
        wgpuCommandEncoderCopyBufferToBuffer(encoder, g.timesOut, 0, p.staging->buffer, list.fetchSize, p.marks * 16);
    }
    WGPUCommandBuffer commands = wgpuCommandEncoderFinish(encoder, nullptr);
    wgpuQueueSubmit(g.queue, 1, &commands);
    wgpuCommandBufferRelease(commands);
    wgpuCommandEncoderRelease(encoder);

    if (p.size == 0)  // (nothing to read: those after it are waited for)
        return finish(p, true);
    WGPUBufferMapCallbackInfo mapped = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    mapped.mode = WGPUCallbackMode_AllowSpontaneous;
    mapped.userdata1 = &p;
    mapped.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void* pending, void*) {
        finish(*static_cast<Pending*>(pending), status == WGPUMapAsyncStatus_Success);
    };
    wgpuBufferMapAsync(p.staging->buffer, WGPUMapMode_Read, 0, p.size, mapped);
}

class WebGpu final : public Backend
{
public:
    Gpu* g = new Gpu;

    ~WebGpu() override
    {
        onMain([gpu = g] { destroy(gpu); });
    }
    const char* name() const override { return g->name.c_str(); }

    void submit(List& list) override
    {
        Pending* p = new Pending;
        list.native = p;
        onMain([gpu = g, all = &list, p] { run(*gpu, *all, *p); });
    }
    bool wait(List& list) override
    {
        Pending& p = *static_cast<Pending*>(list.native);
        waitFor(p.done);
        if (!p.ok)
            return false;
        list.fetched = list.fetches.empty() ? nullptr : p.staging->bytes.data();
        for (size_t i = 0; i < p.marks; ++i)
        {
            uint64_t ticks[2];
            memcpy(ticks, p.staging->bytes.data() + list.fetchSize + 16 * i, sizeof(ticks));
            list.markMs[i] = ticks[1] > ticks[0] ? float(double(ticks[1] - ticks[0]) * 1e-6) : 0.0f;
        }
        return true;
    }
    void done(List& list) override
    {
        Pending* p = static_cast<Pending*>(list.native);
        p->staging->used = false;
        delete p;
        list.native = nullptr;
    }
    bool checksArgs() const override { return true; }
    void free(std::unique_ptr<Resource> resource) override
    {
        if (void* shared = resource->shared)
            onMain([gpu = g, shared] {
                forgetGroups(*gpu);
                SDL_ReleaseGPUBuffer(s_device.load(), static_cast<SDL_GPUBuffer*>(shared));
            });
        else if (void* native = resource->native)
            onMain([gpu = g, native] {
                forgetGroups(*gpu);
                wgpuBufferDestroy(static_cast<WGPUBuffer>(native));
                wgpuBufferRelease(static_cast<WGPUBuffer>(native));
            });
    }
};

}  // namespace

std::unique_ptr<Backend> makeBackend(char* error, int errorCapacity)
{
    auto made = std::make_unique<WebGpu>();
    onMain([g = made->g] { create(*g); });
    waitFor(made->g->ready);
    if (made->g->error.empty())
        return made;
    snprintf(error, size_t(errorCapacity), "%s", made->g->error.c_str());
    return nullptr;
}

}  // namespace fxgpu

void gpuUseDeviceOf(void* sdlDevice)
{
    fxgpu::s_device.store(static_cast<SDL_GPUDevice*>(sdlDevice));
}

void gpuYield(float ms)
{
    if (emscripten_is_main_browser_thread() && !fxgpu::runTasks())
        falconSleep(ms);
}

void gpuWakeYielding(void)
{
    fxgpu::onMain([] {});
}
