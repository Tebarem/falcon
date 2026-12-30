#include "gpu_device.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <intrin.h>
#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

// (made from the shaders by the build: k_<entry>, an array of DXIL words)
#include "physics_shaders.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kStorageSlots = 25, kInputSlots = 4, kMaxMarks = 32, kLists = 32;
constexpr UINT kPushParam = 0, kParamsParam = 1, kStorageParam = 2, kInputParam = kStorageParam + kStorageSlots;

std::atomic<void*> s_sdlDevice{nullptr};
std::atomic<const GpuD3D12HostHooks*> s_hooks{nullptr};

struct Marks
{
    const char* names[kMaxMarks];
    float ms[kMaxMarks];
    int count = 0;
};

// What a submitted command list needs until it is done.
struct Submission
{
    ComPtr<ID3D12CommandAllocator> allocator;
    int slice = -1;  // (paced) which of its step's
    UINT64 fenceValue = 0;
    Marks marks;
    bool pending = false;  // (its marks are not read yet)
};

// Lets command lists that were submitted already begin when they are due: each waits on the GPU for its value of a
// fence, which this signals from a thread of its own.
struct Pacer
{
    struct Gate
    {
        UINT64 value;
        LONGLONG due;  // (QueryPerformanceCounter)
    };
    ComPtr<ID3D12Fence> fence;
    std::mutex mutex;
    std::deque<Gate> gates;
    UINT64 value = 0;
    HANDLE changed = nullptr, timer = nullptr;
    LONGLONG frequency = 1;
    bool hurry = false, quit = false;
    std::thread thread;

    bool start(ID3D12Device* device)
    {
        if (thread.joinable())
            return true;
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        frequency = f.QuadPart;
        if (!fence && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return false;
        if (!changed)
            changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!timer)
            timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer)  // (before Windows 10 1803: to a millisecond or so)
            timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!changed || !timer)
            return false;
        thread = std::thread([this] { run(); });
        return true;
    }
    ~Pacer()
    {
        if (thread.joinable())
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                quit = true;
            }
            SetEvent(changed);
            thread.join();
        }
        if (timer)
            CloseHandle(timer);
        if (changed)
            CloseHandle(changed);
    }
    static LONGLONG now()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    }
    // The value to wait for (0: none, it may begin at once).
    UINT64 add(LONGLONG due)
    {
        UINT64 v;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (hurry || (due <= now() && gates.empty()))
                return 0;
            v = ++value;
            gates.push_back({v, due});
        }
        SetEvent(changed);
        return v;
    }
    void setHurry(bool on)
    {
        std::lock_guard<std::mutex> lock(mutex);
        hurry = on;
        if (on && !gates.empty())
        {
            fence->Signal(gates.back().value);
            gates.clear();
        }
    }
    void run()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        SetThreadDescription(GetCurrentThread(), L"Physics GPU pacing");
        for (;;)
        {
            LONGLONG next = -1;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (quit)
                {
                    if (!gates.empty())
                        fence->Signal(gates.back().value);
                    return;
                }
                const LONGLONG t = now();
                while (!gates.empty() && gates.front().due <= t)
                {
                    fence->Signal(gates.front().value);
                    gates.pop_front();
                }
                if (!gates.empty())
                    next = gates.front().due - t;
            }
            if (next < 0)
            {
                WaitForSingleObject(changed, INFINITE);
                continue;
            }
            LARGE_INTEGER in;
            in.QuadPart = -(next * 10000000 / frequency + 1);
            SetWaitableTimer(timer, &in, 0, nullptr, nullptr, FALSE);
            const HANDLE any[] = {changed, timer};
            WaitForMultipleObjects(2, any, FALSE, INFINITE);
        }
    }
};

} // namespace

struct GpuDevice
{
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    Submission submissions[kLists];
    int now = 0;  // the one that is recording, or was last
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12CommandSignature> dispatchSignature;
    ComPtr<ID3D12PipelineState> pipelines[KERNEL_COUNT];
    ComPtr<ID3D12QueryHeap> queries;
    ComPtr<ID3D12Resource> queryResults;
    ComPtr<ID3D12Resource> readbackStage;
    uint64_t readbackStageSize = 0;
    void* hostSdl = nullptr;
    ID3D12CommandQueue* directQueue = nullptr;  // owned by SDL
    // Main-thread-only 3-slot staging ring for directQueue reads of GPU_SHARED buffers.
    struct SharedSlot
    {
        void* handle = nullptr;
        ID3D12Resource* res = nullptr;
        uint64_t size = 0;
        UINT64 doneFence = 0;
        ComPtr<ID3D12CommandAllocator> alloc;
    };
    static constexpr int kSharedSlots = 3;
    SharedSlot sharedRing[kSharedSlots];
    int sharedNext = 0;
    ComPtr<ID3D12GraphicsCommandList> copyList;
    ComPtr<ID3D12Fence> directFence;
    HANDLE directEvent = nullptr;
    UINT64 directFenceValue = 0;
    UINT64 waitedDirectFence = 0;
    bool debugInfoQueue = false;
    // Per-command-list D3D12 resource state tracking (all resources start & end in COMMON).
    struct BufferState
    {
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        bool explicitState = false;
    };
    std::unordered_map<ID3D12Resource*, BufferState> listStates;
    UINT64 fenceValue = 0;
    UINT64 frequency = 1;
    int kernel = -1;
    bool uploadToGpu = false;  // (the CPU can write the GPU's memory: resizable BAR)
    Marks done;
    char name[128] = {};
    // What is bound, for the list after a cut.
    UINT64 params = 0, storage[kStorageSlots] = {}, inputs[kInputSlots] = {};
    uint32_t push[4] = {};
    // A paced step: its lists begin spread over a time, each as long after the last as that one took of all of
    // them in the steps before.
    Pacer pacer;
    HANDLE finished = nullptr;
    bool paced = false;
    int slice = 0, sliceCount = 0;  // (sliceCount: of the last paced step)
    LONGLONG paceFrom = 0, paceTime = 0;
    float sliceMs[kLists] = {};
    UINT64 firstTick = 0, lastTick = 0;  // of the lists waited for since the last gpuGetMarks
    double busyMs = 0.0;
    ~GpuDevice()
    {
        if (directEvent)
            CloseHandle(directEvent);
        if (finished)
            CloseHandle(finished);
    }
};

namespace {

bool fail(char* error, int capacity, const char* what, HRESULT hr)
{
    if (error && capacity > 0)
        snprintf(error, size_t(capacity), "%s (0x%08lx)", what, static_cast<unsigned long>(hr));
    return false;
}

bool createResource(GpuDevice* d, GpuBufferKind kind, UINT64 size, ID3D12Resource** out)
{
    D3D12_HEAP_PROPERTIES heap = {};
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    switch (kind)
    {
    case GPU_LOCAL:
    case GPU_SHARED:
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        break;
    case GPU_UPLOAD:
        heap.Type = d->uploadToGpu ? D3D12_HEAP_TYPE_GPU_UPLOAD : D3D12_HEAP_TYPE_UPLOAD;
        if (!d->uploadToGpu)
            state = D3D12_RESOURCE_STATE_GENERIC_READ;
        break;
    case GPU_READBACK:
        // System memory that shaders write straight into: no copy at the end.
        heap.Type = D3D12_HEAP_TYPE_CUSTOM;
        heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
        heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        break;
    }
    return SUCCEEDED(d->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                        IID_PPV_ARGS(out)));
}

bool createRootSignature(GpuDevice* d, char* error, int capacity)
{
    D3D12_ROOT_PARAMETER params[kInputParam + kInputSlots] = {};
    params[kPushParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[kPushParam].Constants.ShaderRegister = 0;
    params[kPushParam].Constants.Num32BitValues = 4;
    params[kParamsParam].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[kParamsParam].Descriptor.ShaderRegister = 1;
    for (int i = 0; i < kStorageSlots; ++i)
    {
        params[kStorageParam + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[kStorageParam + i].Descriptor.ShaderRegister = UINT(i);
    }
    for (int i = 0; i < kInputSlots; ++i)
    {
        params[kInputParam + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[kInputParam + i].Descriptor.ShaderRegister = UINT(i);
    }
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = UINT(sizeof(params) / sizeof(params[0]));
    desc.pParameters = params;
    ComPtr<ID3DBlob> blob, message;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &message);
    if (SUCCEEDED(hr))
        hr = d->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&d->root));
    return SUCCEEDED(hr) || fail(error, capacity, "root signature", hr);
}

bool createPipelines(GpuDevice* d, char* error, int capacity, bool trace)
{
    static const struct
    {
        const char* name;
        const void* code;
        size_t size;
    } kernels[KERNEL_COUNT] = {
#define X(file, entry) {#entry, k_##entry, sizeof(k_##entry)},
        GPU_KERNELS(X)
#undef X
    };
    LARGE_INTEGER freq = {}, t0 = {}, t1 = {};
    QueryPerformanceFrequency(&freq);
    for (int i = 0; i < KERNEL_COUNT; ++i)
    {
        if (trace)
        {
            std::fprintf(stderr, "[d3d12-trace] PSO %d/%d %s (%zu bytes) begin\n", i + 1, KERNEL_COUNT,
                         kernels[i].name, kernels[i].size);
            std::fflush(stderr);
            QueryPerformanceCounter(&t0);
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
        desc.pRootSignature = d->root.Get();
        desc.CS = {kernels[i].code, kernels[i].size};
        HRESULT hr = d->device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&d->pipelines[i]));
        if (trace)
        {
            QueryPerformanceCounter(&t1);
            const double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart);
            std::fprintf(stderr, "[d3d12-trace] PSO %d/%d %s done (%.1f ms, hr=0x%08lx)\n", i + 1, KERNEL_COUNT,
                         kernels[i].name, ms, static_cast<unsigned long>(hr));
            std::fflush(stderr);
        }
        if (FAILED(hr))
            return fail(error, capacity, kernels[i].name, hr);
    }
    return true;
}

bool createAll(GpuDevice* d, char* error, int capacity)
{
    const bool trace = GetEnvironmentVariableA("BOX3D_GPU_TRACE_INIT", nullptr, 0) > 0;
    auto mark = [&](const char* msg) {
        if (trace)
        {
            std::fprintf(stderr, "[d3d12-trace] %s\n", msg);
            std::fflush(stderr);
        }
    };
    mark("CreateDXGIFactory2 begin");
    ComPtr<IDXGIFactory6> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr))
        return fail(error, capacity, "DXGI factory", hr);
    void* const hostSdl = s_sdlDevice.load();
    const GpuD3D12HostHooks* const hooks = s_hooks.load();
    if (hostSdl && hooks && hooks->getDevice)
    {
        if (ID3D12Device* hostDev = static_cast<ID3D12Device*>(hooks->getDevice(hostSdl)))
        {
            d->device = hostDev;
            d->hostSdl = hostSdl;
            d->directQueue = hooks->getDirectQueue ? static_cast<ID3D12CommandQueue*>(hooks->getDirectQueue(hostSdl)) : nullptr;
            ComPtr<IDXGIAdapter1> adapter;
            if (SUCCEEDED(factory->EnumAdapterByLuid(d->device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))))
            {
                DXGI_ADAPTER_DESC1 info = {};
                adapter->GetDesc1(&info);
                WideCharToMultiByte(CP_UTF8, 0, info.Description, -1, d->name, int(sizeof(d->name)) - 1, nullptr, nullptr);
            }
            mark("Reusing host SDL3 D3D12 device");
        }
    }
    if (!d->device)
    {
        if (GetEnvironmentVariableA("BOX3D_GPU_DEBUG", nullptr, 0) > 0)
        {
            mark("EnableDebugLayer begin");
            ComPtr<ID3D12Debug1> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
            {
                debug->EnableDebugLayer();
                if (GetEnvironmentVariableA("BOX3D_GPU_GBV", nullptr, 0) > 0)
                    debug->SetEnableGPUBasedValidation(TRUE);
            }
        }
        mark("EnumAdapterByGpuPreference begin");
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
        if (FAILED(hr))
            return fail(error, capacity, "no adapter", hr);
        DXGI_ADAPTER_DESC1 info = {};
        adapter->GetDesc1(&info);
        if (info.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            return fail(error, capacity, "only a software adapter", E_NOINTERFACE);
        WideCharToMultiByte(CP_UTF8, 0, info.Description, -1, d->name, int(sizeof(d->name)) - 1, nullptr, nullptr);
        mark("D3D12CreateDevice begin");
        hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d->device));
        if (FAILED(hr))
            return fail(error, capacity, "D3D12 device", hr);
        mark("D3D12CreateDevice done");
    }
    // (with BOX3D_GPU_DEBUG: break only when a debugger is attached so headless tests do not hang in WER)
    if (IsDebuggerPresent())
    {
        ComPtr<ID3D12InfoQueue> messages;
        if (SUCCEEDED(d->device.As(&messages)))
        {
            messages->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
            messages->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
        }
    }
    d->debugInfoQueue = GetEnvironmentVariableA("BOX3D_GPU_DEBUG", nullptr, 0) > 0;
    D3D12_FEATURE_DATA_SHADER_MODEL model = {D3D_SHADER_MODEL_6_0};
    if (FAILED(d->device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) ||
        model.HighestShaderModel < D3D_SHADER_MODEL_6_0)
        return fail(error, capacity, "no shader model 6.0", E_NOINTERFACE);
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 options = {};
    if (SUCCEEDED(d->device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options, sizeof(options))))
        d->uploadToGpu = options.GPUUploadHeapSupported;

    mark("CreateCommandQueue begin");
    D3D12_COMMAND_QUEUE_DESC queue = {};
    queue.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    queue.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    hr = d->device->CreateCommandQueue(&queue, IID_PPV_ARGS(&d->queue));
    for (Submission& s : d->submissions)
        if (SUCCEEDED(hr))
            hr = d->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&s.allocator));
    if (SUCCEEDED(hr))
        hr = d->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, d->submissions[0].allocator.Get(), nullptr,
                                          IID_PPV_ARGS(&d->list));
    if (SUCCEEDED(hr))
        hr = d->list->Close();
    if (SUCCEEDED(hr))
        hr = d->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d->fence));
    if (FAILED(hr))
        return fail(error, capacity, "compute queue", hr);
    d->finished = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    d->queue->GetTimestampFrequency(&d->frequency);

    mark("createRootSignature begin");
    if (!createRootSignature(d, error, capacity) || !createPipelines(d, error, capacity, trace))
        return false;
    mark("createPipelines done");

    D3D12_INDIRECT_ARGUMENT_DESC argument = {};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC signature = {};
    signature.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
    signature.NumArgumentDescs = 1;
    signature.pArgumentDescs = &argument;
    hr = d->device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&d->dispatchSignature));
    if (FAILED(hr))
        return fail(error, capacity, "command signature", hr);

    D3D12_QUERY_HEAP_DESC queries = {};
    queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    queries.Count = kLists * (kMaxMarks + 1);
    hr = d->device->CreateQueryHeap(&queries, IID_PPV_ARGS(&d->queries));
    if (FAILED(hr))
        return fail(error, capacity, "query heap", hr);
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kLists * (kMaxMarks + 1) * sizeof(UINT64);
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = d->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&d->queryResults));
    return SUCCEEDED(hr) || fail(error, capacity, "query results", hr);
}

UINT firstQuery(int submission)
{
    return UINT(submission * (kMaxMarks + 1));
}

// Until a submission is done; its marks go to the device's. False when the device was lost.
bool finish(GpuDevice* d, Submission& s)
{
    UINT64 done = d->fence->GetCompletedValue();
    for (int spin = 0; spin < 1024 && done < s.fenceValue; ++spin)
    {
        for (int i = 0; i < 32; ++i)
            _mm_pause();
        done = d->fence->GetCompletedValue();
    }
    while (done < s.fenceValue)
    {
        if (done == UINT64_MAX)
            return false;
        if (d->finished && SUCCEEDED(d->fence->SetEventOnCompletion(s.fenceValue, d->finished)))
            WaitForSingleObject(d->finished, 5000);
        else
            Sleep(1);
        done = d->fence->GetCompletedValue();
    }
    if (done == UINT64_MAX)
        return false;
    if (!s.pending)
        return true;
    s.pending = false;
    const size_t first = firstQuery(int(&s - d->submissions));
    UINT64* ticks = nullptr;
    D3D12_RANGE range = {first * sizeof(UINT64), (first + size_t(s.marks.count) + 1) * sizeof(UINT64)};
    if (s.marks.count > 0 && SUCCEEDED(d->queryResults->Map(0, &range, reinterpret_cast<void**>(&ticks))))
    {
        ticks += first;
        const float took = float(double(ticks[s.marks.count] - ticks[0]) * 1000.0 / double(d->frequency));
        if (s.slice >= 0)
            d->sliceMs[s.slice] = d->sliceMs[s.slice] > 0.0f ? d->sliceMs[s.slice] + (took - d->sliceMs[s.slice]) * 0.2f : took;
        d->busyMs += took;
        d->firstTick = d->firstTick == 0 || ticks[0] < d->firstTick ? ticks[0] : d->firstTick;
        d->lastTick = ticks[s.marks.count] > d->lastTick ? ticks[s.marks.count] : d->lastTick;
        for (int i = 0; i < s.marks.count && d->done.count < kMaxMarks; ++i)
        {
            d->done.names[d->done.count] = s.marks.names[i];
            d->done.ms[d->done.count++] = float(double(ticks[i + 1] - ticks[i]) * 1000.0 / double(d->frequency));
        }
        D3D12_RANGE none = {0, 0};
        d->queryResults->Unmap(0, &none);
    }
    return true;
}

bool waitDirectFence(GpuDevice* d, UINT64 target)
{
    if (!d || !d->directFence || target == 0)
        return true;
    UINT64 done = d->directFence->GetCompletedValue();
    while (done < target)
    {
        if (done == UINT64_MAX)
            return false;
        if (d->directEvent && SUCCEEDED(d->directFence->SetEventOnCompletion(target, d->directEvent)))
            WaitForSingleObject(d->directEvent, 5000);
        else
            Sleep(1);
        done = d->directFence->GetCompletedValue();
    }
    return done != UINT64_MAX;
}

void drainInfoQueue(GpuDevice* d)
{
    if (!d || !d->debugInfoQueue || !d->device)
        return;
    ComPtr<ID3D12InfoQueue> iq;
    if (FAILED(d->device.As(&iq)))
        return;
    const UINT64 count = iq->GetNumStoredMessages();
    for (UINT64 i = 0; i < count; ++i)
    {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0)
            continue;
        std::vector<uint8_t> buf(len);
        auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(iq->GetMessage(i, msg, &len)))
            continue;
        if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION || msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR)
        {
            std::fprintf(stderr, "[d3d12-debug] (id=%d) %s\n", int(msg->ID), msg->pDescription ? msg->pDescription : "");
            std::fflush(stderr);
        }
    }
    iq->ClearStoredMessages();
}

void ensureState(GpuDevice* d, const GpuBuffer* buffer, D3D12_RESOURCE_STATES want, bool isExplicit)
{
    if (!d || !buffer || !buffer->resource)
        return;
    if (buffer->kind == GPU_UPLOAD && !d->uploadToGpu)
        return;  // permanently GENERIC_READ
    ID3D12Resource* res = static_cast<ID3D12Resource*>(buffer->resource);
    auto it = d->listStates.find(res);
    if (it == d->listStates.end())
    {
        if (!isExplicit)
        {
            // Implicit promotion from COMMON on first use in this command list.
            d->listStates.emplace(res, GpuDevice::BufferState{want, false});
            return;
        }
        if (want == D3D12_RESOURCE_STATE_COMMON)
            return;  // already in COMMON; no-op
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = want;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        d->list->ResourceBarrier(1, &b);
        d->listStates.emplace(res, GpuDevice::BufferState{want, true});
        return;
    }
    GpuDevice::BufferState& cur = it->second;
    if (cur.state == want)
    {
        if (isExplicit && want == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
        {
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = res;
            d->list->ResourceBarrier(1, &b);
        }
        return;
    }
    D3D12_RESOURCE_BARRIER barriers[2] = {};
    UINT count = 0;
    if (cur.state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
    {
        barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[count].UAV.pResource = res;
        ++count;
    }
    barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[count].Transition.pResource = res;
    barriers[count].Transition.StateBefore = cur.state;
    barriers[count].Transition.StateAfter = want;
    barriers[count].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ++count;
    d->list->ResourceBarrier(count, barriers);
    cur.state = want;
    cur.explicitState = true;
}

} // namespace

GpuDevice* gpuCreateDevice(char* error, int errorCapacity)
{
    GpuDevice* d = new GpuDevice;
    if (createAll(d, error, errorCapacity))
        return d;
    delete d;
    return nullptr;
}

void gpuDestroyDevice(GpuDevice* d)
{
    if (!d)
        return;
    gpuWait(d);
    if (d->directFence && d->directFenceValue > 0)
        waitDirectFence(d, d->directFenceValue);
    if (d->hostSdl)
    {
        if (const GpuD3D12HostHooks* hooks = s_hooks.load(); hooks && hooks->releaseSharedBuffer)
        {
            for (GpuDevice::SharedSlot& slot : d->sharedRing)
            {
                if (slot.handle)
                {
                    hooks->releaseSharedBuffer(d->hostSdl, slot.handle);
                    slot.handle = nullptr;
                    slot.res = nullptr;
                    slot.size = 0;
                }
            }
        }
    }
    delete d;
}

const char* gpuDeviceName(const GpuDevice* d)
{
    return d->name;
}

bool gpuReserve(GpuDevice* d, GpuBuffer* buffer, GpuBufferKind kind, uint64_t size, bool keep)
{
    if (buffer->resource && buffer->size >= size)
        return true;
    if (!gpuWait(d))
        return false;
    uint64_t room = buffer->size + buffer->size / 2;
    size = (size > room ? size : room);
    size = ((size > 65536 ? size : 65536) + 65535) & ~uint64_t(65535);

    GpuBuffer grown = {};
    grown.kind = kind;
    grown.size = size;
    // Keep GPU_SHARED buffers as pure compute-owned D3D12 GPU_LOCAL resources so the physics
    // background thread never calls SDL_CreateGPUBuffer/SDL_ReleaseGPUBuffer directly.
    const GpuBufferKind allocKind = (kind == GPU_SHARED) ? GPU_LOCAL : kind;
    ComPtr<ID3D12Resource> made;
    if (!createResource(d, allocKind, size, &made))
        return false;
    ID3D12Resource* resPtr = made.Get();
    grown.address = made->GetGPUVirtualAddress();
    if (allocKind == GPU_UPLOAD || allocKind == GPU_READBACK)
    {
        D3D12_RANGE none = {0, 0};
        if (FAILED(made->Map(0, allocKind == GPU_UPLOAD ? &none : nullptr, &grown.mapped)))
            return false;
    }
    if (keep && buffer->resource)
    {
        if (allocKind == GPU_LOCAL)
        {
            gpuBegin(d);
            d->list->CopyBufferRegion(resPtr, 0, static_cast<ID3D12Resource*>(buffer->resource), 0, buffer->size);
            gpuSubmit(d);
            if (!gpuWait(d))
                return false;
        }
        else
        {
            memcpy(grown.mapped, buffer->mapped, buffer->size);
        }
    }
    gpuFreeBuffer(d, buffer);
    grown.resource = made.Detach();
    *buffer = grown;
    return true;
}

void gpuFreeBuffer(GpuDevice* d, GpuBuffer* buffer)
{
    if (buffer->kind == GPU_SHARED && d && d->directFence && d->directFenceValue > 0)
        waitDirectFence(d, d->directFenceValue);
    if (buffer->resource)
        static_cast<ID3D12Resource*>(buffer->resource)->Release();
    *buffer = {};
}

void gpuSetD3D12HostHooks(const GpuD3D12HostHooks* hooks)
{
    s_hooks.store(hooks);
}

void gpuUseDeviceOf(void* sdlDevice)
{
    s_sdlDevice.store(sdlDevice);
}
void gpuYield(float) {}
void gpuWakeYielding(void) {}

bool gpuChecksArgs(const GpuDevice*)
{
    return false;
}

void* gpuShare(GpuDevice* d, const GpuBuffer* buffer)
{
    // Main-thread-only: copies `buffer` (COMMON) into a 3-slot SDL-owned staging ring on directQueue
    // with full bidirectional fence sync (compute -> direct here; direct -> compute in gpuSubmit).
    if (!d || !buffer || !buffer->resource || !buffer->size || !d->hostSdl || !d->directQueue)
        return nullptr;
    const GpuD3D12HostHooks* hooks = s_hooks.load();
    if (!hooks || !hooks->createSharedBuffer || !hooks->releaseSharedBuffer)
        return nullptr;

    if (!d->directFence)
    {
        if (FAILED(d->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&d->directFence))))
            return nullptr;
    }
    if (!d->directEvent)
    {
        d->directEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!d->directEvent)
            return nullptr;
    }
    for (GpuDevice::SharedSlot& s : d->sharedRing)
    {
        if (!s.alloc && FAILED(d->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc))))
            return nullptr;
    }
    if (!d->copyList)
    {
        if (FAILED(d->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, d->sharedRing[0].alloc.Get(), nullptr,
                                                IID_PPV_ARGS(&d->copyList))))
            return nullptr;
        d->copyList->Close();
    }

    GpuDevice::SharedSlot& slot = d->sharedRing[d->sharedNext];
    d->sharedNext = (d->sharedNext + 1) % GpuDevice::kSharedSlots;
    if (!waitDirectFence(d, slot.doneFence))
        return nullptr;

    if (!slot.handle || slot.size < buffer->size)
    {
        if (slot.handle)
        {
            hooks->releaseSharedBuffer(d->hostSdl, slot.handle);
            slot.handle = nullptr;
            slot.res = nullptr;
            slot.size = 0;
        }
        uint32_t state = 0;
        void* rawRes = nullptr;
        void* handle = hooks->createSharedBuffer(d->hostSdl, buffer->size, &rawRes, &state);
        if (!handle || !rawRes)
            return nullptr;
        slot.handle = handle;
        slot.res = static_cast<ID3D12Resource*>(rawRes);
        slot.size = buffer->size;
    }

    if (d->fence && d->fenceValue > 0)
        d->directQueue->Wait(d->fence.Get(), d->fenceValue);

    if (FAILED(slot.alloc->Reset()) || FAILED(d->copyList->Reset(slot.alloc.Get(), nullptr)))
        return nullptr;
    D3D12_RESOURCE_BARRIER toDst = {};
    toDst.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    toDst.Transition.pResource = slot.res;
    toDst.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    toDst.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    toDst.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    d->copyList->ResourceBarrier(1, &toDst);

    d->copyList->CopyBufferRegion(slot.res, 0, static_cast<ID3D12Resource*>(buffer->resource), 0, buffer->size);

    D3D12_RESOURCE_BARRIER toSrv = toDst;
    toSrv.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    toSrv.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    d->copyList->ResourceBarrier(1, &toSrv);
    if (FAILED(d->copyList->Close()))
        return nullptr;

    ID3D12CommandList* lists[] = {d->copyList.Get()};
    d->directQueue->ExecuteCommandLists(1, lists);
    d->directQueue->Signal(d->directFence.Get(), ++d->directFenceValue);
    slot.doneFence = d->directFenceValue;
    return slot.handle;
}

bool gpuIsShared(const GpuDevice*)
{
    return false;
}

// (upload and readback heaps are the same memory for both)
void gpuWrote(GpuDevice*, const GpuBuffer*, uint64_t, uint64_t) {}
void gpuFetch(GpuDevice*, const GpuBuffer*, uint64_t) {}
void gpuFetchStamped(GpuDevice*, const GpuBuffer*, uint64_t, uint32_t, uint32_t, uint32_t) {}
bool gpuFetchNow(GpuDevice*, const GpuBuffer*, uint64_t) { return true; }

static void beginList(GpuDevice* d)
{
    d->now = (d->now + 1) % kLists;
    Submission& s = d->submissions[d->now];
    if (d->fence->GetCompletedValue() < s.fenceValue)
        gpuHurry(d, true);  // (as many lists as there are, and not one of them done)
    finish(d, s);
    s.slice = -1;
    s.allocator->Reset();
    d->list->Reset(s.allocator.Get(), nullptr);
    d->listStates.clear();
    d->list->SetComputeRootSignature(d->root.Get());
    d->kernel = -1;
    s.marks.count = 0;
    d->list->EndQuery(d->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery(d->now));
}

void gpuBegin(GpuDevice* d)
{
    beginList(d);
    d->params = 0;
    memset(d->storage, 0, sizeof(d->storage));
    memset(d->inputs, 0, sizeof(d->inputs));
}

void gpuCut(GpuDevice* d)
{
    if (!d->paced || d->slice >= kLists / 2 - 1)
        return;
    gpuSubmit(d);
    beginList(d);
    if (d->params)
        d->list->SetComputeRootConstantBufferView(kParamsParam, d->params);
    for (int i = 0; i < kStorageSlots; ++i)
        if (d->storage[i])
            d->list->SetComputeRootUnorderedAccessView(kStorageParam + UINT(i), d->storage[i]);
    for (int i = 0; i < kInputSlots; ++i)
        if (d->inputs[i])
            d->list->SetComputeRootShaderResourceView(kInputParam + UINT(i), d->inputs[i]);
    d->list->SetComputeRoot32BitConstants(kPushParam, 4, d->push, 0);
}

void gpuPace(GpuDevice* d, float ms)
{
    d->paced = ms > 0.0f && d->pacer.start(d->device.Get());
    d->slice = 0;
    d->paceFrom = Pacer::now();
    d->paceTime = LONGLONG(double(ms) * 0.001 * double(d->pacer.frequency));
}

void gpuHurry(GpuDevice* d, bool on)
{
    d->pacer.setHurry(on);
}

// When a paced step's next list is due (none measured yet: evenly).
static LONGLONG dueNext(const GpuDevice* d)
{
    double before = 0.0, all = 0.0;
    const int count = d->sliceCount > 0 ? d->sliceCount : 12;
    for (int i = 0; i < count || i < d->slice; ++i)
    {
        const double ms = d->sliceMs[i] > 0.0f ? d->sliceMs[i] : 0.5;
        before += i < d->slice ? ms : 0.0;
        all += ms;
    }
    return d->paceFrom + LONGLONG(before / all * double(d->paceTime));
}

void gpuBindParams(GpuDevice* d, const GpuBuffer* buffer)
{
    d->params = buffer->address;
    d->list->SetComputeRootConstantBufferView(kParamsParam, buffer->address);
}

void gpuBindStorage(GpuDevice* d, int slot, const GpuBuffer* buffer)
{
    ensureState(d, buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, false);
    d->storage[slot] = buffer->address;
    d->list->SetComputeRootUnorderedAccessView(kStorageParam + UINT(slot), buffer->address);
}

void gpuBindInput(GpuDevice* d, int slot, const GpuBuffer* buffer, uint64_t offset)
{
    ensureState(d, buffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
    d->inputs[slot] = buffer->address + offset;
    d->list->SetComputeRootShaderResourceView(kInputParam + UINT(slot), buffer->address + offset);
}

void gpuPush(GpuDevice* d, uint32_t count, uint32_t start, uint32_t a, uint32_t b)
{
    const uint32_t values[4] = {count, start, a, b};
    memcpy(d->push, values, sizeof(values));
    d->list->SetComputeRoot32BitConstants(kPushParam, 4, values, 0);
}

static void setKernel(GpuDevice* d, GpuKernel kernel)
{
    if (d->kernel == int(kernel))
        return;
    d->kernel = int(kernel);
    d->list->SetPipelineState(d->pipelines[kernel].Get());
}

void gpuDispatch(GpuDevice* d, GpuKernel kernel, uint32_t groups)
{
    if (groups == 0)
        return;
    setKernel(d, kernel);
    d->list->Dispatch(groups, 1, 1);
}

void gpuDispatchIndirect(GpuDevice* d, GpuKernel kernel, const GpuBuffer* args, uint64_t offset)
{
    ensureState(d, args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, false);
    setKernel(d, kernel);
    d->list->ExecuteIndirect(d->dispatchSignature.Get(), 1, static_cast<ID3D12Resource*>(args->resource), offset,
                             nullptr, 0);
}

void gpuBarrier(GpuDevice* d)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    d->list->ResourceBarrier(1, &barrier);
}

void gpuBarrierToArgs(GpuDevice* d, const GpuBuffer* buffer)
{
    ensureState(d, buffer, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
}

void gpuBarrierFromArgs(GpuDevice* d, const GpuBuffer* buffer)
{
    ensureState(d, buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
}

void gpuBarrierToInput(GpuDevice* d, const GpuBuffer* buffer)
{
    ensureState(d, buffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
}

void gpuBarrierToShared(GpuDevice* d, const GpuBuffer* buffer)
{
    ensureState(d, buffer, D3D12_RESOURCE_STATE_COMMON, true);
}

bool gpuCopyBuffer(GpuDevice* d, const GpuBuffer* dst, uint64_t dstOff, const GpuBuffer* src, uint64_t srcOff, uint64_t size)
{
    if (!size)
        return true;
    if (!dst || !dst->resource || !src || !src->resource)
        return false;
    gpuBegin(d);
    d->list->CopyBufferRegion(static_cast<ID3D12Resource*>(dst->resource), dstOff,
                              static_cast<ID3D12Resource*>(src->resource), srcOff, size);
    gpuSubmit(d);
    return gpuWait(d);
}

bool gpuReadbackBuffer(GpuDevice* d, const GpuBuffer* src, uint64_t srcOff, void* dstCpu, uint64_t size)
{
    if (!size)
        return true;
    if (!src || !src->resource || !dstCpu)
        return false;
    if (d->readbackStageSize < size)
    {
        if (!gpuWait(d))
            return false;
        d->readbackStage.Reset();
        uint64_t allocSize = ((size > 65536 ? size : 65536) + 65535) & ~uint64_t(65535);
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = allocSize;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(d->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, IID_PPV_ARGS(&d->readbackStage))))
            return false;
        d->readbackStageSize = allocSize;
    }
    gpuBegin(d);
    d->list->CopyBufferRegion(d->readbackStage.Get(), 0, static_cast<ID3D12Resource*>(src->resource), srcOff, size);
    gpuSubmit(d);
    if (!gpuWait(d))
        return false;
    void* ptr = nullptr;
    D3D12_RANGE range = {0, size_t(size)};
    if (FAILED(d->readbackStage->Map(0, &range, &ptr)))
        return false;
    memcpy(dstCpu, ptr, size_t(size));
    D3D12_RANGE none = {0, 0};
    d->readbackStage->Unmap(0, &none);
    return true;
}

void gpuMark(GpuDevice* d, const char* name)
{
    Marks& m = d->submissions[d->now].marks;
    if (m.count == kMaxMarks)
        return;
    m.names[m.count++] = name;
    d->list->EndQuery(d->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, firstQuery(d->now) + UINT(m.count));
}

void gpuSubmit(GpuDevice* d)
{
    Submission& s = d->submissions[d->now];
    // Return any explicitly transitioned resources back to COMMON before closing the list.
    std::vector<D3D12_RESOURCE_BARRIER> toCommon;
    for (const auto& [res, st] : d->listStates)
    {
        if (st.explicitState && st.state != D3D12_RESOURCE_STATE_COMMON)
        {
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = res;
            b.Transition.StateBefore = st.state;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            toCommon.push_back(b);
        }
    }
    if (!toCommon.empty())
        d->list->ResourceBarrier(UINT(toCommon.size()), toCommon.data());
    d->listStates.clear();

    const UINT first = firstQuery(d->now);
    d->list->ResolveQueryData(d->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, UINT(s.marks.count) + 1,
                              d->queryResults.Get(), first * sizeof(UINT64));
    d->list->Close();
    if (d->directFence && d->directFenceValue > d->waitedDirectFence)
    {
        d->queue->Wait(d->directFence.Get(), d->directFenceValue);
        d->waitedDirectFence = d->directFenceValue;
    }
    if (d->paced)
    {
        if (const UINT64 gate = d->pacer.add(dueNext(d)))
            d->queue->Wait(d->pacer.fence.Get(), gate);
        s.slice = d->slice < kLists ? d->slice++ : -1;
    }
    ID3D12CommandList* lists[] = {d->list.Get()};
    d->queue->ExecuteCommandLists(1, lists);
    d->queue->Signal(d->fence.Get(), ++d->fenceValue);
    s.fenceValue = d->fenceValue;
    s.pending = true;
}

bool gpuWait(GpuDevice* d)
{
    if (d->paced)
        gpuHurry(d, true);
    bool ok = true;
    for (int i = 1; i <= kLists; ++i)  // (the older first)
        ok = finish(d, d->submissions[(d->now + i) % kLists]) && ok;
    drainInfoQueue(d);
    return ok;
}

bool gpuWaitPaced(GpuDevice* d)
{
    // (Asleep: it takes most of a step's time, by design.)
    if (!d->finished)
        d->finished = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (d->finished && d->fence->GetCompletedValue() < d->fenceValue &&
        SUCCEEDED(d->fence->SetEventOnCompletion(d->fenceValue, d->finished)))
        WaitForSingleObject(d->finished, INFINITE);
    d->sliceCount = d->paced ? d->slice : d->sliceCount;
    d->paced = false;
    return gpuWait(d);
}

float gpuTakeIdle(GpuDevice* d)
{
    const double span = d->lastTick > d->firstTick ? double(d->lastTick - d->firstTick) * 1000.0 / double(d->frequency) : 0.0;
    const double idle = span - d->busyMs;
    d->firstTick = d->lastTick = 0;
    d->busyMs = 0.0;
    return idle > 0.0 ? float(idle) : 0.0f;
}

int gpuGetMarks(GpuDevice* d, const char** names, float* ms, int capacity)
{
    int count = d->done.count < capacity ? d->done.count : capacity;
    memcpy(names, d->done.names, size_t(count) * sizeof(*names));
    memcpy(ms, d->done.ms, size_t(count) * sizeof(*ms));
    d->done.count = 0;
    return count;
}
