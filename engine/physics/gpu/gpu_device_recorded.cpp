#include "gpu_device_recorded.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>

#include "physics_kernels.h"  // (generated: every file's)

using namespace fxgpu;

namespace {

constexpr int kSlots = 30;  // (as in physics_types.slang: u0..u15, t0..t4, u16..u24)
constexpr int kInputSlot = 16;
constexpr int kInputs = 5;

double nowMs()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

Part partOf(const GpuBuffer* buffer, uint64_t offset = 0)
{
    return {static_cast<Resource*>(buffer->resource), buffer->address + offset};
}

}  // namespace

struct GpuDevice
{
    std::unique_ptr<Backend> backend;
    std::unique_ptr<List> next = std::make_unique<List>();  // being recorded, or what is to go before the next one
    std::vector<std::unique_ptr<List>> submitted;
    Part bound[kSlots];
    uint32_t lastId = 0;
    Resource* shared = nullptr;      // the renderer reads this one,
    std::unique_ptr<Resource> kept;  // and it was freed since
    bool lost = false;
    double waitedMs = 0.0, busyMs = 0.0;
    int markCount = 0;
    const char* markNames[kMostMarks];
    float markMs[kMostMarks];
};

const GpuKernelCode& fxgpu::codeOf(GpuKernel kernel)
{
    static const GpuKernelCode* const all[KERNEL_COUNT] = {
#define X(file, entry) &k_##entry,
        GPU_KERNELS(X)
#undef X
    };
    return *all[kernel];
}

bool fxgpu::detailedMarks()
{
    static const bool on = getenv("BOX3D_GPU_TIMES") != nullptr;
    return on;
}

GpuDevice* gpuCreateDevice(char* error, int errorCapacity)
{
    std::unique_ptr<Backend> backend = makeBackend(error, errorCapacity);
    if (!backend)
        return nullptr;
    GpuDevice* d = new GpuDevice;
    d->backend = std::move(backend);
    return d;
}

void gpuDestroyDevice(GpuDevice* d)
{
    if (!d)
        return;
    gpuWait(d);
    for (std::unique_ptr<Resource>& r : d->next->freed)
        d->backend->free(std::move(r));
    if (d->kept)
        d->backend->free(std::move(d->kept));
    delete d;
}

const char* gpuDeviceName(const GpuDevice* d)
{
    return d->backend->name();
}

bool gpuReserve(GpuDevice* d, GpuBuffer* buffer, GpuBufferKind kind, uint64_t size, bool keep)
{
    if (buffer->resource && buffer->size >= size)
        return true;
    if (d->lost)
        return false;
    const uint64_t room = buffer->size + buffer->size / 2;
    size = size > room ? size : room;
    size = ((size > 65536 ? size : 65536) + 65535) & ~uint64_t(65535);

    auto made = std::make_unique<Resource>();
    made->kind = kind;
    made->size = size;
    made->id = ++d->lastId;
    if (kind != GPU_LOCAL && kind != GPU_SHARED)
    {
        made->memory.reset(new (std::nothrow) uint8_t[size]());
        if (!made->memory)
            return false;
    }
    if (keep && buffer->resource)
    {
        Resource* old = static_cast<Resource*>(buffer->resource);
        if (kind == GPU_LOCAL || kind == GPU_SHARED)
        {
            d->next->copies.push_back({old, made.get(), old->size, 0, 0});
        }
        else
        {
            if (!gpuWait(d))
                return false;
            memcpy(made->memory.get(), old->memory.get(), old->size);
        }
    }
    gpuFreeBuffer(d, buffer);
    buffer->kind = kind;
    buffer->size = size;
    buffer->mapped = made->memory.get();
    buffer->address = 0;
    buffer->resource = made.release();
    return true;
}

// (when the next list is through: those before it may still use it, and that one copies from it)
void gpuFreeBuffer(GpuDevice* d, GpuBuffer* buffer)
{
    if (buffer->resource)
        d->next->freed.emplace_back(static_cast<Resource*>(buffer->resource));
    *buffer = {};
}

void gpuBegin(GpuDevice* d)
{
    memset(d->bound, 0, sizeof(d->bound));
    d->next->pushes.push_back({});
}

void gpuBindParams(GpuDevice* d, const GpuBuffer* buffer)
{
    d->next->params = partOf(buffer);
    d->next->writes.push_back({d->next->params, kParamsSize});
}

void gpuBindStorage(GpuDevice* d, int slot, const GpuBuffer* buffer)
{
    d->bound[slot < kInputSlot ? slot : slot + kInputs] = partOf(buffer);
}

void gpuBindInput(GpuDevice* d, int slot, const GpuBuffer* buffer, uint64_t offset)
{
    d->bound[kInputSlot + slot] = partOf(buffer, offset);
}

void gpuWrote(GpuDevice* d, const GpuBuffer* buffer, uint64_t offset, uint64_t size)
{
    if (size > 0)
        d->next->writes.push_back({partOf(buffer, offset), (size + 3) & ~uint64_t(3)});
}

void gpuFetchStamped(GpuDevice* d, const GpuBuffer* buffer, uint64_t size, uint32_t stride, uint32_t stampAt, uint32_t stamp)
{
    if (size == 0)
        return;
    List& list = *d->next;
    list.fetches.push_back({static_cast<Resource*>(buffer->resource), size, stride, stampAt, stamp, list.fetchSize});
    list.fetchSize += (size + 15) & ~uint64_t(15);
}

void gpuFetch(GpuDevice* d, const GpuBuffer* buffer, uint64_t size)
{
    gpuFetchStamped(d, buffer, size, 0, 0, 0);
}

bool gpuFetchNow(GpuDevice* d, const GpuBuffer* buffer, uint64_t size)
{
    gpuBegin(d);
    gpuFetch(d, buffer, size);
    gpuSubmit(d);
    return gpuWait(d);
}

void gpuPush(GpuDevice* d, uint32_t count, uint32_t start, uint32_t a, uint32_t b)
{
    d->next->pushes.push_back({{count, start, a, b}});
}

static void record(GpuDevice* d, GpuKernel kernel, uint32_t groups, Part args)
{
    List& list = *d->next;
    list.dispatches.push_back({kernel, groups, args, uint32_t(list.pushes.size() - 1), uint32_t(list.parts.size())});
    const GpuKernelCode& code = codeOf(kernel);
    for (uint32_t i = 0; i < code.bufferCount; ++i)
        list.parts.push_back(d->bound[code.buffers[i].slot]);
}

void gpuDispatch(GpuDevice* d, GpuKernel kernel, uint32_t groups)
{
    if (groups > 0)
        record(d, kernel, groups, {});
}

void gpuDispatchIndirect(GpuDevice* d, GpuKernel kernel, const GpuBuffer* args, uint64_t offset)
{
    record(d, kernel, 0, partOf(args, offset));
}

// (each dispatch sees what those before it did)
void gpuBarrier(GpuDevice*) {}
void gpuBarrierToArgs(GpuDevice*, const GpuBuffer*) {}
void gpuBarrierFromArgs(GpuDevice*, const GpuBuffer*) {}
void gpuBarrierToInput(GpuDevice*, const GpuBuffer*) {}
void gpuBarrierToShared(GpuDevice*, const GpuBuffer*) {}
void gpuSetD3D12HostHooks(const GpuD3D12HostHooks*) {}

bool gpuCopyBuffer(GpuDevice* d, const GpuBuffer* dst, uint64_t dstOff, const GpuBuffer* src, uint64_t srcOff, uint64_t size)
{
    if (!size)
        return true;
    if (!dst || !dst->resource || !src || !src->resource)
        return false;
    gpuBegin(d);
    d->next->copies.push_back({static_cast<Resource*>(src->resource), static_cast<Resource*>(dst->resource), size, srcOff, dstOff});
    gpuSubmit(d);
    return gpuWait(d);
}

bool gpuReadbackBuffer(GpuDevice* d, const GpuBuffer* src, uint64_t srcOff, void* dstCpu, uint64_t size)
{
    if (!size)
        return true;
    if (!src || !src->resource || !dstCpu)
        return false;
    gpuBegin(d);
    List& list = *d->next;
    list.fetches.push_back({static_cast<Resource*>(src->resource), size, 0, 0, 0, list.fetchSize, srcOff, dstCpu});
    list.fetchSize += (size + 15) & ~uint64_t(15);
    gpuSubmit(d);
    return gpuWait(d);
}

void gpuMark(GpuDevice* d, const char* name)
{
    List& list = *d->next;
    if (detailedMarks() && list.marks.size() + 1 < size_t(kMostMarks))
        list.marks.push_back({name, uint32_t(list.dispatches.size())});
}

void gpuSubmit(GpuDevice* d)
{
    List& list = *d->next;
    if (!list.dispatches.empty() && (list.marks.empty() || list.marks.back().end < list.dispatches.size()))
        list.marks.push_back({"step", uint32_t(list.dispatches.size())});
    d->submitted.push_back(std::move(d->next));
    d->next = std::make_unique<List>();
    if (!d->lost)
        d->backend->submit(list);
}

// (a browser's frames wait for the GPU on a thread of their own, and Vulkan and Metal have one queue here)
void gpuPace(GpuDevice*, float) {}
void gpuCut(GpuDevice*) {}
void gpuHurry(GpuDevice*, bool) {}

bool gpuWaitPaced(GpuDevice* d)
{
    return gpuWait(d);
}

bool gpuIsShared(const GpuDevice*)
{
    return true;
}

bool gpuChecksArgs(const GpuDevice* d)
{
    return d->backend->checksArgs();
}

void* gpuShare(GpuDevice* d, const GpuBuffer* buffer)
{
    if (d->kept)
        d->backend->free(std::move(d->kept));
    d->shared = static_cast<Resource*>(buffer->resource);
    return d->shared && !d->lost ? d->shared->shared : nullptr;
}

static void take(const List& list)
{
    for (const Fetch& f : list.fetches)
    {
        const uint8_t* from = list.fetched + f.at;
        if (f.dstCpu)
        {
            memcpy(f.dstCpu, from, f.size);
            continue;
        }
        uint8_t* to = f.from->memory.get();
        if (f.stride == 0)
        {
            memcpy(to, from, f.size);
            continue;
        }
        for (uint64_t at = 0; at + f.stride <= f.size; at += f.stride)
        {
            uint32_t stamp;
            memcpy(&stamp, from + at + f.stampAt, 4);
            if (stamp == f.stamp)
                memcpy(to + at, from + at, f.stride);
        }
    }
}

bool gpuWait(GpuDevice* d)
{
    const double begin = nowMs();
    for (std::unique_ptr<List>& list : d->submitted)
    {
        if (d->lost || !d->backend->wait(*list))
        {
            d->lost = true;
            continue;
        }
        if (list->fetched)
            take(*list);
        for (size_t i = 0; i < list->marks.size(); ++i)
        {
            d->busyMs += list->markMs[i];
            int k = 0;  // (the steps' parts come several times)
            while (k < d->markCount && d->markNames[k] != list->marks[i].name)
                ++k;
            if (k == kMostMarks)
                continue;
            if (k == d->markCount)
                d->markNames[d->markCount++] = list->marks[i].name, d->markMs[k] = 0.0f;
            d->markMs[k] += list->markMs[i];
        }
        d->backend->done(*list);
    }
    for (std::unique_ptr<List>& list : d->submitted)
        for (std::unique_ptr<Resource>& r : list->freed)
        {
            if (r.get() == d->shared)
                d->kept = std::move(r);
            else
                d->backend->free(std::move(r));
        }
    d->submitted.clear();
    d->waitedMs += nowMs() - begin;
    return !d->lost;
}

float gpuTakeIdle(GpuDevice* d)
{
    const double idle = d->waitedMs - d->busyMs;
    d->waitedMs = d->busyMs = 0.0;
    return idle > 0.0 ? float(idle) : 0.0f;
}

int gpuGetMarks(GpuDevice* d, const char** names, float* ms, int capacity)
{
    const int count = d->markCount < capacity ? d->markCount : capacity;
    memcpy(names, d->markNames, size_t(count) * sizeof(*names));
    memcpy(ms, d->markMs, size_t(count) * sizeof(*ms));
    d->markCount = 0;
    return count;
}
