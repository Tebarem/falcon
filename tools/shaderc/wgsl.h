#pragma once

#include <string>
#include <vector>

// Slang's WGSL made into what SDL_GPU's WebGPU backend and browsers take (WGSL for the browser build; the shaders
// themselves stay as they are). Slang is given the source through source() and the macros of macros(), and
// what it emits goes through fix():
// - Bindings: a sampled texture takes two, the texture at 2k and its sampler at 2k + 1, and what follows moves up.
// - Atomics: Slang has none on byte address buffers for WGSL. The Interlocked functions become ours (kAtomicsModule),
//   and a buffer or groupshared variable they are used on is declared atomic, its other uses atomicLoad / atomicStore.
// - Storage textures get the format of their [format("...")], and are write-only unless something loads from them.
//   Two-channel ones that are read too become four-channel (rg16float -> rgba16float): the engine has to make
//   the texture so.
// - SV_PrimitiveID and SV_ClipDistance0..3 go through as plain varyings and are made builtins afterwards; so is a
//   depth that a fragment shader returns, which Slang takes for a colour.
namespace fxwgsl {

struct Macro {
    const char* name;
    const char* value;
};
const std::vector<Macro>& macros();

// The module the shaders' Interlocked calls are given (imported by source()'s result).
extern const char* const kAtomicsModuleName;
extern const char* const kAtomicsModule;

// What the source says that the emitted code no longer does.
struct Hints {
    std::vector<std::pair<std::string, std::string>> formats;  // rw texture -> WGSL format
    std::string primitive;                                     // the SV_PrimitiveID parameter
    std::vector<std::string> depth;                            // fragment entries that return SV_Depth
    std::vector<std::string> clip;                             // the SV_ClipDistance0..n members, in order
    std::vector<std::pair<std::string, unsigned>> slots;       // what the entry point uses in its resource set
};
// `kernels`: what it includes may have atomics as well.
std::string source(const std::string& text, Hints& hints, bool kernels = false);

// `samplers`: how many sampled textures the entry's resource set starts with; `resourceSet`: that set.
bool fix(std::string& code, const Hints& hints, unsigned resourceSet, unsigned samplers, bool fragment, std::string& why);

}  // namespace fxwgsl
