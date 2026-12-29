#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Compute kernels that aren't the renderer's (--kernels: the physics', engine/physics/gpu). They bind by the slots of one
// large set, of which each uses a few, and don't follow SDL_GPU's binding model. What an entry point uses is told in
// its table (GpuKernelCode, engine/physics/gpu/kernel_code.h), and for SDL_GPU its SPIR-V is given SDL's sets:
//   set 0: the buffers it only reads, set 1: those it writes (both in the order of their slots), set 2: the uniforms
namespace fxkernels {

struct Buffer {
    unsigned slot;     // its binding in the source
    unsigned index;    // in SDL's set
    bool written;
};

struct Kernel {
    std::string name, wgsl, msl, mslEntry;
    std::vector<uint8_t> spirv;
    std::vector<Buffer> buffers;  // by slot
    unsigned threads = 1;
};

// From WGSL: the buffers and what is written.
bool readWgsl(Kernel& kernel, std::string& why);
// The SPIR-V with SDL's bindings, and MSL from it.
bool bindForSdl(Kernel& kernel, std::string& why);

// The header with the kernels of one source file: a static const GpuKernelCode k_<entry> each.
std::string header(const std::string& source, const std::vector<Kernel>& kernels);

}  // namespace fxkernels
