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
    X(upload_physics, uploadBodyProps)                                                                                 \
    X(upload_physics, uploadBodyPoses)                                                                                 \
    X(upload_physics, uploadShapes)                                                                                    \
    X(upload_physics, uploadAabbs)                                                                                     \
    X(upload_physics, uploadWords)                                                                                     \
    X(upload_physics, clearWords)                                                                                      \
    X(upload_physics, clearCounters)                                                                                   \
    X(upload_physics, storeCounters)                                                                                   \
    X(find_contacts, resetPool)                                                                                        \
    X(find_contacts, keepContacts)                                                                                     \
    X(find_contacts, seedContacts)                                                                                     \
    X(find_contacts, settlePool)                                                                                       \
    X(find_contacts, insertShapes)                                                                                     \
    X(find_contacts, sumCells)                                                                                         \
    X(find_contacts, placeShapes)                                                                                      \
    X(find_contacts, writeFindArgs)                                                                                    \
    X(find_contacts, findPairs)                                                                                        \
    X(find_contacts, findLargePairs)                                                                                   \
    X(find_contacts, findStaticPairs)                                                                                  \
    X(find_contacts, storeContacts)                                                                                    \
    X(freeze_bodies, noteSpeeds)                                                                                       \
    X(freeze_bodies, spreadUnrest)                                                                                     \
    X(freeze_bodies, spreadFurther)                                                                                    \
    X(freeze_bodies, freezeBodies)                                                                                     \
    X(narrow_phase, cullContacts)                                                                                      \
    X(narrow_phase, writeNarrowPhaseArgs)                                                                              \
    X(narrow_phase, collideRound)                                                                                      \
    X(narrow_phase, collideHullAndRound)                                                                               \
    X(narrow_phase, collideHullPairs)                                                                                  \
    X(narrow_phase, collideLargeHullPairs)                                                                             \
    X(sort_regions, forgetPlaces)                                                                                      \
    X(sort_regions, makeRegionKeys)                                                                                    \
    X(sort_regions, countDigits)                                                                                       \
    X(sort_regions, moveByDigit)                                                                                       \
    X(sort_regions, takePlaces)                                                                                        \
    X(color_contacts, markCpuColors)                                                                                   \
    X(color_contacts, keepColors)                                                                                      \
    X(color_contacts, writeTouchingArgs)                                                                               \
    X(color_contacts, writeColorArgs)                                                                                  \
    X(color_contacts, proposeColors)                                                                                   \
    X(color_contacts, claimColors)                                                                                     \
    X(color_contacts, overflowColors)                                                                                  \
    X(color_contacts, countStretches)                                                                                  \
    X(color_contacts, writeColorRanges)                                                                                \
    X(color_contacts, sortByColor)                                                                                     \
    X(contact_solver, takeBodies)                                                                                      \
    X(contact_solver, prepareContacts)                                                                                 \
    X(contact_solver, prepareCpuContacts)                                                                              \
    X(contact_solver, integrateVelocities)                                                                             \
    X(contact_solver, integratePositions)                                                                              \
    X(contact_solver, pushContacts)                                                                                    \
    X(contact_solver, relaxContacts)                                                                                   \
    X(contact_solver, restituteContacts)                                                                               \
    X(contact_solver, pushOverflow)                                                                                    \
    X(contact_solver, relaxOverflow)                                                                                   \
    X(contact_solver, restituteOverflow)                                                                               \
    X(contact_solver, storeImpulses)                                                                                   \
    X(contact_solver, storeCpuImpulses)                                                                                \
    X(solve_regions, solveRegions)                                                                                     \
    X(solve_regions, restituteRegions)                                                                                 \
    X(finish_step, startWays)                                                                                          \
    X(finish_step, finishBodies)                                                                                       \
    X(finish_step, finishShapes)                                                                                       \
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
} GpuBufferKind;

typedef struct GpuBuffer
{
    void* resource;
    void* mapped;  // (upload, readback)
    uint64_t address;
    uint64_t size;
    GpuBufferKind kind;
} GpuBuffer;

typedef struct GpuDevice GpuDevice;

// The renderer's device (an SDL_GPUDevice), for those that share it; null before it goes. D3D12's makes its own.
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
