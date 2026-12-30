// What the devices that aren't D3D12's have in common (gpu_device_recorded.cpp): a list of commands is recorded here, and
// a back end runs it as a whole.
// - gpu_device_webgpu.cpp: in a browser. WebGPU belongs to the page's main thread, and a step is on another.
// - gpu_device_sdl.cpp: on the renderer's SDL_GPU device, for Vulkan and Metal.
// Neither has memory that both the CPU and shaders see. What is uploaded or read back is kept twice: here in memory
// (GpuBuffer::mapped), and on the GPU. gpuWrote and gpuFetch tell what goes over.
#pragma once

#include "gpu_device.h"
#include "kernel_code.h"

#include <atomic>
#include <memory>
#include <vector>

namespace fxgpu {

struct Resource
{
    GpuBufferKind kind;
    uint64_t size;
    std::unique_ptr<uint8_t[]> memory;  // (upload, readback)
    void* native = nullptr;             // the back end's, made when it first needs it
    void* shared = nullptr;             // the same as an SDL_GPUBuffer, if it is one
    uint32_t id = 0;
};

struct Part  // of a resource, from an offset on
{
    Resource* resource = nullptr;
    uint64_t offset = 0;
};

struct Dispatch
{
    GpuKernel kernel;
    uint32_t groups;
    Part args;  // (or as many as it says there)
    uint32_t push;  // which of the list's
    uint32_t firstPart;  // of the list's: one for each of the kernel's buffers
};

struct Push
{
    uint32_t values[4];
};

struct Write
{
    Part to;
    uint64_t size;
};

struct Copy
{
    Resource *from, *to;
    uint64_t size;
    uint64_t srcOff = 0, dstOff = 0;
};

struct Fetch
{
    Resource* from;
    uint64_t size;
    uint32_t stride, stampAt, stamp;  // (stride 0: all of it)
    uint64_t at;                      // in what came back
    uint64_t srcOff = 0;
    void* dstCpu = nullptr;           // optional direct destination (for GPU_LOCAL / GPU_SHARED readback)
};

struct Mark
{
    const char* name;
    uint32_t end;  // the first dispatch after it
};

constexpr uint32_t kParamsSize = 256;
constexpr int kMostMarks = 32;

// In this order: the copies, the writes, the dispatches, the fetches; then what is freed goes.
struct List
{
    std::vector<Copy> copies;
    std::vector<Write> writes;
    Part params;
    std::vector<Push> pushes;
    std::vector<Part> parts;
    std::vector<Dispatch> dispatches;
    std::vector<Fetch> fetches;
    uint64_t fetchSize = 0;
    std::vector<Mark> marks;
    std::vector<std::unique_ptr<Resource>> freed;

    // The back end's: what came back, and how long the marks took (ms).
    const uint8_t* fetched = nullptr;
    float markMs[kMostMarks] = {};
    void* native = nullptr;
};

class Backend
{
public:
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    // The list stays as it is until wait() was called for it, and then done().
    virtual void submit(List& list) = 0;
    virtual bool wait(List& list) = 0;
    virtual void done(List& list) = 0;
    // (its lists are done)
    virtual void free(std::unique_ptr<Resource> resource) = 0;
    virtual bool checksArgs() const { return false; }
};

// Null, and why.
std::unique_ptr<Backend> makeBackend(char* error, int errorCapacity);

const GpuKernelCode& codeOf(GpuKernel kernel);
// Whether each mark's time is measured by itself (BOX3D_GPU_TIMES), or a list's as a whole.
bool detailedMarks();

}  // namespace fxgpu
