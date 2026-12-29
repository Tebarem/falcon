// A kernel as falcon_shaderc --kernels compiles it (tools/shaderc/kernels.h), for the devices that aren't D3D12's.
#pragma once

#include <stdint.h>

typedef struct GpuKernelBuffer
{
    uint8_t slot;     // its [[vk::binding]] in physics_types.slang
    uint8_t index;    // among those read, or those written (SDL_GPU binds them apart)
    bool written;
} GpuKernelBuffer;

typedef struct GpuKernelCode
{
    const char* name;
    const unsigned char* wgsl;   // (text, ends with a zero; the entry point has the kernel's name)
    const unsigned char* spirv;  // (its entry point is main)
    uint32_t spirvSize;
    const unsigned char* msl;
    uint32_t mslSize;
    const char* mslEntry;
    uint32_t threads;  // (in a group: all are lines)
    uint32_t bufferCount;
    GpuKernelBuffer buffers[16];
} GpuKernelCode;
