// The compute device that Box3D's GPU step runs on: buffers, one command list recording at a time (another may
// still be running), and a fence. Not thread-safe: a world has its own.
// - gpu_device_d3d12.cpp, on Windows: its own queue, apart from the renderer's, so that a step doesn't wait behind a frame.
// - gpu_device_sdl.cpp, for Vulkan and Metal, and gpu_device_webgpu.cpp, in a browser: on the renderer's device. (both
//   by way of gpu_device_recorded.cpp)
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// (file, entry point)
#define GPU_KERNELS(X)                                                                                                 \
    X(det_math_test, detMathSelfTest)                                                                                  \
    X(upload_physics, uploadBodyProps)                                                                                 \
    X(upload_physics, uploadBodyPoses)                                                                                 \
    X(upload_physics, uploadShapes)                                                                                    \
    X(upload_physics, uploadAabbs)                                                                                     \
    X(upload_physics, uploadWords)                                                                                     \
    X(upload_physics, clearWords)                                                                                      \
    X(upload_physics, clearCounters)                                                                                   \
    X(upload_physics, clearWarmTable)                                                                                  \
    X(upload_physics, clearWarmSlots)                                                                                  \
    X(upload_physics, storeCounters)                                                                                   \
    X(freeze_bodies, freezeBodies)                                                                                     \
    X(freeze_bodies, countFrozenShapes)                                                                                \
    X(freeze_bodies, placeFrozenShapes)                                                                                \
    X(freeze_bodies, clearFrozenGrid)                                                                                  \
    X(sort_tiles, clearTileMap)                                                                                        \
    X(sort_tiles, countActiveGroups)                                                                                   \
    X(sort_tiles, scanBlocks)                                                                                          \
    X(sort_tiles, addBlockOffsets)                                                                                     \
    X(sort_tiles, scatterActive)                                                                                       \
    X(sort_tiles, radixHistogram)                                                                                      \
    X(sort_tiles, radixScatter)                                                                                        \
    X(sort_tiles, gatherSortedAndReset)                                                                                \
    X(sort_tiles, copyInactiveStates)                                                                                  \
    X(sort_tiles, clearActiveGrid)                                                                                     \
    X(sort_tiles, countActiveShapes)                                                                                   \
    X(sort_tiles, copyCellCounts)                                                                                      \
    X(sort_tiles, copyFrozenCellCounts)                                                                                \
    X(sort_tiles, storeFrozenOffsets)                                                                                  \
    X(sort_tiles, placeActiveShapes)                                                                                   \
    X(broad_narrow, broadActive)                                                                                       \
    X(broad_narrow, broadFrozen)                                                                                       \
    X(broad_narrow, broadLarge)                                                                                        \
    X(broad_narrow, broadStatic)                                                                                       \
    X(broad_narrow, narrowRound)                                                                                       \
    X(broad_narrow, narrowBox)                                                                                         \
    X(broad_narrow, writeBroadArgs)                                                                                    \
    X(broad_narrow, writeSolveArgs)                                                                                    \
    X(narrow_phase, collideHullQueue)                                                                                  \
    X(tile_solver, prepTileScan)                                                                                       \
    X(tile_solver, storeTileOffsets)                                                                                   \
    X(tile_solver, scatterIntraContacts)                                                                               \
    X(tile_solver, prepTiles)                                                                                          \
    X(tile_solver, tileSubstep)                                                                                        \
    X(boundary_solver, prepareCpuContacts)                                                                             \
    X(boundary_solver, clearBoundaryClaims)                                                                            \
    X(boundary_solver, initBoundaryColors)                                                                             \
    X(boundary_solver, proposeBoundaryColors)                                                                          \
    X(boundary_solver, claimBoundaryColors)                                                                            \
    X(boundary_solver, finishBoundaryColors)                                                                           \
    X(boundary_solver, writeBoundaryColorArgs)                                                                         \
    X(boundary_solver, scatterBoundaryColors)                                                                          \
    X(boundary_solver, applyBoundaryWarmStart)                                                                         \
    X(boundary_solver, boundaryPushColor)                                                                              \
    X(boundary_solver, boundaryRelaxColor)                                                                             \
    X(boundary_solver, boundaryPushOverflow)                                                                           \
    X(boundary_solver, boundaryRelaxOverflow)                                                                          \
    X(boundary_solver, applyBoundaryDelta)                                                                             \
    X(boundary_solver, restituteBouncy)                                                                                \
    X(boundary_solver, storeWarmAndEvents)                                                                             \
    X(boundary_solver, storeCpuImpulses)                                                                               \
    X(finish_step, startWays)                                                                                          \
    X(finish_step, finishBodies)                                                                                       \
    X(finish_step, finishShapes)                                                                                       \
    X(finish_step, hashWorldState)                                                                                     \
    X(sweep_bodies, writeSweepArgs)                                                                                    \
    X(sweep_bodies, sweepShapes)                                                                                       \
    X(sweep_bodies, stopBodies)                                                                                        \
    X(sweep_bodies, finishFastShapes)                                                                                  \
    X(find_islands, startIslands)                                                                                      \
    X(find_islands, joinIslands)                                                                                       \
    X(find_islands, markRestless)                                                                                      \
    X(find_islands, countRestful)

typedef enum GpuKernel
{
#define X(file, entry) KERNEL_##entry,
    GPU_KERNELS(X)
#undef X
        KERNEL_COUNT
} GpuKernel;

typedef enum GpuBufferKind
{
    GPU_LOCAL,     // the GPU's own
    GPU_UPLOAD,    // written by the CPU (in order: it may be write-combined), read by shaders
    GPU_READBACK,  // written by shaders, read by the CPU
    GPU_SHARED,    // GPU-resident VRAM written by compute and directly readable by the renderer (no CPU mirror)
} GpuBufferKind;

typedef struct GpuBuffer
{
    void* resource;
    void* mapped;        // (upload, readback)
    void* sharedHandle;  // SDL_GPUBuffer* when allocated via host D3D12 hooks
    uint64_t address;
    uint64_t size;
    GpuBufferKind kind;
} GpuBuffer;

typedef struct GpuDevice GpuDevice;

// Host interop hooks (registered by the renderer on D3D12 so Box3D and physbench stay SDL3-free).
typedef struct GpuD3D12HostHooks
{
    void* (*getDevice)(void* sdlDevice);
    void* (*getDirectQueue)(void* sdlDevice);
    void* (*createSharedBuffer)(void* sdlDevice, uint64_t size, void** outD3D12Resource, uint32_t* outState);
    void  (*releaseSharedBuffer)(void* sdlDevice, void* sdlBuffer);
} GpuD3D12HostHooks;
void gpuSetD3D12HostHooks(const GpuD3D12HostHooks* hooks);

// The renderer's device (an SDL_GPUDevice), for those that share it; null before it goes.
void gpuUseDeviceOf(void* sdlDevice);
// In a browser, on the page's main thread: does what steps on other threads have for the GPU, and gives the thread back to
// the browser, for so long or until there is something new (gpuWakeYielding, from any thread). Who waits for a step there
// has to, as it needs both. Elsewhere it does nothing.
void gpuYield(float ms);
void gpuWakeYielding(void);

// Null (and why, in error) when the machine has no GPU for it.
GpuDevice* gpuCreateDevice(char* error, int errorCapacity);
void gpuDestroyDevice(GpuDevice* device);
const char* gpuDeviceName(const GpuDevice* device);

// Makes a buffer hold at least size bytes, with room to grow; its contents are kept only if keep.
// No commands may be recording; a buffer that grows waits for those submitted. False when out of memory.
bool gpuReserve(GpuDevice* device, GpuBuffer* buffer, GpuBufferKind kind, uint64_t size, bool keep);
void gpuFreeBuffer(GpuDevice* device, GpuBuffer* buffer);

// Not every device's buffers are where both the CPU and shaders see them. The CPU has written this part of an upload
// buffer, for the next list submitted (what is bound at an offset has to be told as a part of its own);
void gpuWrote(GpuDevice* device, const GpuBuffer* buffer, uint64_t offset, uint64_t size);
// and it wants the first so many bytes of a readback buffer as they are after the list that is being recorded;
void gpuFetch(GpuDevice* device, const GpuBuffer* buffer, uint64_t size);
// of an array of things of `stride` bytes, only those with this stamp (a uint at stampAt): the others may be newer here;
void gpuFetchStamped(GpuDevice* device, const GpuBuffer* buffer, uint64_t size, uint32_t stride, uint32_t stampAt, uint32_t stamp);
// or now. (nothing recording, or submitted)
bool gpuFetchNow(GpuDevice* device, const GpuBuffer* buffer, uint64_t size);

void gpuBegin(GpuDevice* device);
void gpuBindParams(GpuDevice* device, const GpuBuffer* buffer);
void gpuBindStorage(GpuDevice* device, int slot, const GpuBuffer* buffer);  // u<slot>
void gpuBindInput(GpuDevice* device, int slot, const GpuBuffer* buffer, uint64_t offset);  // t<slot>
void gpuPush(GpuDevice* device, uint32_t count, uint32_t start, uint32_t a, uint32_t b);
void gpuDispatch(GpuDevice* device, GpuKernel kernel, uint32_t groups);
void gpuDispatchIndirect(GpuDevice* device, GpuKernel kernel, const GpuBuffer* args, uint64_t offset);
// What was dispatched before is done, and seen, before what comes after.
void gpuBarrier(GpuDevice* device);
// The same, for a buffer that shaders wrote and that indirect dispatches (or shaders, as an input) read next.
void gpuBarrierToArgs(GpuDevice* device, const GpuBuffer* buffer);
// (and back, before shaders write it again)
void gpuBarrierFromArgs(GpuDevice* device, const GpuBuffer* buffer);
void gpuBarrierToInput(GpuDevice* device, const GpuBuffer* buffer);
// Transitions a GPU_SHARED buffer back to COMMON so a direct graphics queue can promote/read it cleanly.
void gpuBarrierToShared(GpuDevice* device, const GpuBuffer* buffer);
// VRAM-to-VRAM copy (must be called when no command list is recording).
bool gpuCopyBuffer(GpuDevice* device, const GpuBuffer* dst, uint64_t dstOff, const GpuBuffer* src, uint64_t srcOff, uint64_t size);
// On-demand readback of any GPU_LOCAL/GPU_SHARED buffer slice into CPU memory.
bool gpuReadbackBuffer(GpuDevice* device, const GpuBuffer* src, uint64_t srcOff, void* dstCpu, uint64_t size);
// Marks the time since the last mark (or gpuBegin) under a name (a literal).
void gpuMark(GpuDevice* device, const char* name);
void gpuSubmit(GpuDevice* device);
// A paced step's command lists don't all run at once, in one or two of the renderer's frames: they begin spread
// over so many ms from now (0: at once, as they come). Each gpuCut ends one and goes on in the next, with the same
// buffers bound; without pacing it does nothing.
void gpuPace(GpuDevice* device, float ms);
void gpuCut(GpuDevice* device);
// Someone waits: what is submitted runs at once, until gpuHurry(false). (From any thread.)
void gpuHurry(GpuDevice* device, bool on);
// gpuWait hurries them; this doesn't, and sleeps meanwhile.
bool gpuWaitPaced(GpuDevice* device);
// Whether the renderer's work is on the same queue: a wait takes longer than our own does.
bool gpuIsShared(const GpuDevice* device);
// Whether an indirect dispatch costs a second one that checks its arguments, as in a browser.
bool gpuChecksArgs(const GpuDevice* device);
// The buffer as the renderer's (an SDL_GPUBuffer), to read what lists left in it; null when it isn't on the renderer's
// device. It stays until the next one is asked for, also when it is freed. Not while lists are recorded.
void* gpuShare(GpuDevice* device, const GpuBuffer* buffer);
// How long the GPU had nothing of ours to do between the lists waited for since the last call, ms.
float gpuTakeIdle(GpuDevice* device);
// Until the last submitted commands are done. False when the device was lost.
bool gpuWait(GpuDevice* device);
// The marks of the commands waited for since the last call.
int gpuGetMarks(GpuDevice* device, const char** names, float* ms, int capacity);

#ifdef __cplusplus
}
#endif
