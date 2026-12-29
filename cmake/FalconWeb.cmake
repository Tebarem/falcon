# The browser build: the engine as WebAssembly (32-bit, threads, SIMD) drawing through SDL_GPU's WebGPU backend.
# - Threads need SharedArrayBuffer: the page is served cross-origin isolated (tools/web/serve.mjs does).
# - The main thread waits for the GPU and for the next frame with JSPI (WebAssembly's stack switching): a wait
#   gives the thread back to the browser. No call from JavaScript other than main may wait.
# - Exceptions are WebAssembly's own: NativeAOT's code uses them, and JSPI can't suspend through JavaScript's.
# - What isn't there: the HTML UI (Ember), FSR, DLSS, Steam Audio (sounds are panned), QUIC, Steam, Tracy, the
#   editor.
#
# The tools that run while building (falcon_shaderc, falcon_schemagen) are the host's own: FALCON_HOST_TOOLS, where
# a native build left them, and FALCON_HOST_SCRIPTS, its scripts/jit (build.ps1 -Preset web builds both first, in
# build/release/). The page is one project's game: FALCON_WEB_PROJECT (runtime/web).

set(fx_web_flags "-pthread -msimd128 -msse4.1 -fwasm-exceptions -Wno-pthreads-mem-growth")
# (asserts carry __FILE__: not where it was built, in a program that is published)
string(APPEND fx_web_flags " \"-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=\"")
foreach(lang C CXX)
  string(APPEND CMAKE_${lang}_FLAGS " ${fx_web_flags}")
  # (no debug info: the module's size is what a visitor waits for)
  string(REPLACE " -g" "" CMAKE_${lang}_FLAGS_RELEASE "${CMAKE_${lang}_FLAGS_RELEASE}")
endforeach()
set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

foreach(option FALCON_UI FALCON_FSR FALCON_DLSS FALCON_STEAM_AUDIO FALCON_QUIC FALCON_STEAMWORKS FALCON_TRACY
    FALCON_EMBED_DATA)
  set(${option} OFF CACHE BOOL "" FORCE)
endforeach()

set(FALCON_HOST_TOOLS "" CACHE PATH "Where the native build's falcon_shaderc and falcon_schemagen are")
if(CMAKE_HOST_WIN32)
  set(fx_host_suffix .exe)
endif()
foreach(tool falcon_shaderc falcon_schemagen)
  if(NOT EXISTS "${FALCON_HOST_TOOLS}/${tool}${fx_host_suffix}")
    message(FATAL_ERROR "${tool} is not in FALCON_HOST_TOOLS (${FALCON_HOST_TOOLS}): build it with a native preset first")
  endif()
  add_executable(${tool} IMPORTED GLOBAL)
  set_target_properties(${tool} PROPERTIES IMPORTED_LOCATION "${FALCON_HOST_TOOLS}/${tool}${fx_host_suffix}")
endforeach()

# Third-party sources that count on headers other standard libraries pull in, or on x86's SSE being all there.
function(falcon_web_fix_dependencies)
  target_compile_options(enkiTS PRIVATE "SHELL:-include cstdlib")
  target_compile_options(xatlas PRIVATE "SHELL:-include cstdlib")
  target_compile_options(manifold PUBLIC "SHELL:-include istream")
endfunction()
add_compile_definitions(STBIR_NO_SIMD)
