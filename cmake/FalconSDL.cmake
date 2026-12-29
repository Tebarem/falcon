# Builds our SDL fork (external/sdl-src/SDL, https://github.com/Tebarem/SDL: upstream's main, with its WebGPU
# backend, the external-texture extension and start-up fixes) as a static library linked into falcon.exe, with
# patches of the engine's own on top (cmake/patches/sdl3-falcon-*.patch, none of them for upstream):
# - timestamps: GPU timestamp queries that can be written between any two passes.
# - static: the extensions' API macros drop dllimport / dllexport under SDL_FALCON_STATIC.
# - native: the D3D12 device and command list behind SDL_GPU's (FSR, DLSS).
# - descriptor-heaps fixes a D3D12 bug that upstream SDL still has: a draw's descriptors could be written past the
#   end of a GPU descriptor heap (a crash in the driver once Ember's draws bound up to 12 samplers each); room for
#   all of a draw's or dispatch's tables is now reserved before any is written, and every table is bound again
#   after a heap change.
# - fence-refs fixes another (D3D12 and Vulkan): a fence from SubmitGPUCommandBufferAndAcquireFence was the command
#   buffer's own, so releasing it before the GPU signalled it put it back in the pool while it was still in flight;
#   reused, the old signal marked a newer command buffer done and its allocator was reset while it ran (D3D12 error
#   #552, sometimes a hung device). The caller now gets a reference of its own.
# - webgpu, for the browser build: a device with the adapter's own limits and primitive_index; bind group layouts
#   from what each shader declares and only what its pipeline uses (the backend took everything that happened to be
#   bound, and knew no comparison samplers); waits that give the browser its thread back for a task, not for a 4 ms
#   timer; shaders and pipelines that can be created on any thread (the modules are made by the one that draws).
#
# The pristine submodule is never modified: it is copied into the build tree once,
# patched there, and re-copied whenever the SDL revision or a patch changes.

set(FX_SDL_SOURCE "${CMAKE_SOURCE_DIR}/external/sdl-src/SDL")
# (a worktree may link to another checkout's submodules: file(COPY) would copy the link itself)
file(REAL_PATH "${FX_SDL_SOURCE}" FX_SDL_SOURCE)
set(FX_SDL_ROOT "${CMAKE_BINARY_DIR}/_deps/sdl-falcon")
set(FX_SDL_STAMP "${FX_SDL_ROOT}/.falcon-stamp")

execute_process(
  COMMAND git -C "${FX_SDL_SOURCE}" rev-parse HEAD
  OUTPUT_VARIABLE fx_sdl_rev OUTPUT_STRIP_TRAILING_WHITESPACE
  COMMAND_ERROR_IS_FATAL ANY)
# (in this order: each patch was made on top of the ones before it)
set(fx_sdl_patches)
set(fx_sdl_stamp_expected "${fx_sdl_rev}")
foreach(fx_sdl_name timestamps static native descriptor-heaps fence-refs webgpu)
  set(fx_sdl_patch "${CMAKE_SOURCE_DIR}/cmake/patches/sdl3-falcon-${fx_sdl_name}.patch")
  file(SHA256 "${fx_sdl_patch}" fx_sdl_hash)
  list(APPEND fx_sdl_patches "${fx_sdl_patch}")
  string(APPEND fx_sdl_stamp_expected "-${fx_sdl_hash}")
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${fx_sdl_patches})

set(fx_sdl_stamp_current "")
if(EXISTS "${FX_SDL_STAMP}")
  file(READ "${FX_SDL_STAMP}" fx_sdl_stamp_current)
endif()

if(NOT fx_sdl_stamp_current STREQUAL fx_sdl_stamp_expected)
  message(STATUS "Falcon: preparing patched SDL (${fx_sdl_rev})")
  file(REMOVE_RECURSE "${FX_SDL_ROOT}")
  file(COPY "${FX_SDL_SOURCE}/" DESTINATION "${FX_SDL_ROOT}/SDL" PATTERN ".git" EXCLUDE)
  # git apply resolves paths against the enclosing repository, so give the copy its own.
  execute_process(COMMAND git init -q WORKING_DIRECTORY "${FX_SDL_ROOT}" COMMAND_ERROR_IS_FATAL ANY)
  foreach(fx_sdl_patch IN LISTS fx_sdl_patches)
    execute_process(
      COMMAND git apply -p1 --whitespace=nowarn "${fx_sdl_patch}"
      WORKING_DIRECTORY "${FX_SDL_ROOT}"
      RESULT_VARIABLE fx_apply_result)
    if(NOT fx_apply_result EQUAL 0)
      message(FATAL_ERROR "Failed to apply ${fx_sdl_patch} to ${fx_sdl_rev}")
    endif()
  endforeach()
  file(WRITE "${FX_SDL_STAMP}" "${fx_sdl_stamp_expected}")
endif()

set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_GPU ON CACHE BOOL "" FORCE)
set(SDL_RENDER OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
set(SDL_TRAY OFF CACHE BOOL "" FORCE)
if(EMSCRIPTEN)
  set(SDL_PTHREADS ON CACHE BOOL "" FORCE)  # (off by default there: not every page has threads)
endif()
add_subdirectory("${FX_SDL_ROOT}/SDL" "${CMAKE_BINARY_DIR}/_deps/sdl-build" EXCLUDE_FROM_ALL)
# SDL and everything that includes its headers: no DLL boundary for the extensions' API.
target_compile_definitions(SDL3-static PUBLIC SDL_FALCON_STATIC)
