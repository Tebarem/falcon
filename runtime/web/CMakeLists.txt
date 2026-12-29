# The browser's program and its page: the engine running one project's game. In bin/: index.html, isolate.js, falcon_web.js and .wasm (the
# game's C# linked in), game.pack (the project's files) and Game/ (its scenes' texture pages, read piece by piece).
set(FALCON_WEB_PROJECT "${CMAKE_SOURCE_DIR}/samples/Demolition" CACHE PATH "The project whose game the page runs")
set(FALCON_HOST_SCRIPTS "" CACHE PATH "The native build's scripts/jit (Falcon.Engine.dll)")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_program(FALCON_DOTNET dotnet REQUIRED)

add_executable(falcon_web main.cpp)
target_link_libraries(falcon_web PRIVATE falcon_engine falcon_cook_lib)
falcon_compile_options(falcon_web STRICT)

# The game's scripts: NativeAOT-LLVM's static library, and the .NET runtime's own from the same package.
set(fx_game "${CMAKE_CURRENT_BINARY_DIR}/game")
set(fx_game_lib "${fx_game}/bin/Release/net10.0/browser-wasm/native/WebGame.a")
file(GLOB_RECURSE fx_game_sources CONFIGURE_DEPENDS "${FALCON_WEB_PROJECT}/Scripts/*.cs")
list(FILTER fx_game_sources EXCLUDE REGEX "/(obj|bin)/")
foreach(name WebGame.csproj NuGet.config)
  configure_file("${CMAKE_SOURCE_DIR}/tools/web/${name}" "${fx_game}/${name}" COPYONLY)
endforeach()
add_custom_command(
  OUTPUT "${fx_game_lib}"
  COMMAND "${CMAKE_COMMAND}" -E rm -rf obj/Release/net10.0/browser-wasm/native bin
  COMMAND "${CMAKE_COMMAND}" -E env --unset=Platform "${FALCON_DOTNET}"  # (Visual Studio's shell says x64)
      msbuild WebGame.csproj -restore -t:Build "-t:ComputeResolvedFilesToPublishList" -nologo -v:q
    -p:Configuration=Release -p:_IsPublishing=true "-p:FalconProject=${FALCON_WEB_PROJECT}" "-p:FalconScripts=${FALCON_HOST_SCRIPTS}"
    "-p:CppCompiler=${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/web/bitcode_clang.py"
  WORKING_DIRECTORY "${fx_game}"
  DEPENDS ${fx_game_sources} "${FALCON_HOST_SCRIPTS}/Falcon.Engine.dll" "${fx_game}/WebGame.csproj" "${CMAKE_SOURCE_DIR}/tools/web/bitcode_clang.py"
  COMMENT "The game's C# to WebAssembly (NativeAOT-LLVM)"
  VERBATIM)
add_custom_target(falcon_web_game DEPENDS "${fx_game_lib}")
add_dependencies(falcon_web falcon_web_game)
set_property(TARGET falcon_web APPEND PROPERTY LINK_DEPENDS "${fx_game_lib}")

file(STRINGS "${CMAKE_SOURCE_DIR}/tools/web/WebGame.csproj" fx_ilc REGEX "<IlcVersion>")
string(REGEX REPLACE ".*<IlcVersion>(.*)</IlcVersion>.*" "\\1" fx_ilc "${fx_ilc}")
if(DEFINED ENV{NUGET_PACKAGES})
  file(TO_CMAKE_PATH "$ENV{NUGET_PACKAGES}" fx_packages)
elseif(CMAKE_HOST_WIN32)
  file(TO_CMAKE_PATH "$ENV{USERPROFILE}/.nuget/packages" fx_packages)
else()
  set(fx_packages "$ENV{HOME}/.nuget/packages")
endif()
# (restored with the game's first build)
set(fx_runtime "${fx_packages}/runtime.browser-wasm.microsoft.dotnet.ilcompiler.llvm/${fx_ilc}/runtimes/browser-wasm/native-hidden")
target_link_libraries(falcon_web PRIVATE -Wl,--whole-archive "${fx_game_lib}" -Wl,--no-whole-archive
  "${fx_runtime}/libbootstrapperdll.o" "${fx_runtime}/libPortableRuntime.a" "${fx_runtime}/libstandalonegc-disabled.a"
  "${fx_runtime}/libaotminipal.a" "${fx_runtime}/libWasmExceptionHandling.a" "${fx_runtime}/libSystem.Native.a"
  "${fx_runtime}/libSystem.Native.TimeZoneData.Invariant.a"
  "${fx_runtime}/libStackTraceIpCanary.o")  # (last, says the package)

target_link_options(falcon_web PRIVATE
  # .NET's stack traces go by the functions' order, which wasm-opt changes: -O1 leaves it out.
  -O1 -Wl,--strip-debug
  # The package's runtime is built without threads: it and the game's code run on the main thread only.
  -Wl,--no-check-features
  -sJSPI
  -sENVIRONMENT=web,worker
  -sSTACK_SIZE=8MB -sDEFAULT_PTHREAD_STACK_SIZE=2MB
  # Grows as the game needs it, up to all 32 bits address; each step is a copy-free grow, but a page may be refused one.
  -sINITIAL_MEMORY=1GB -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=4GB
  # Threads there from the start: one made later runs only once the main thread is back in the browser, and it may be waiting
  # for that very thread. The job system's, the physics step's, the file reads' and the sound's.
  "-sPTHREAD_POOL_SIZE=navigator.hardwareConcurrency+12" -sPTHREAD_POOL_SIZE_STRICT=0
  -sMALLOC=mimalloc
  -sFORCE_FILESYSTEM=1 -sEXPORTED_RUNTIME_METHODS=FS,ENV,HEAPU8
  -sINCOMING_MODULE_JS_API=arguments,canvas,preRun,print,printErr,instantiateWasm,onExit,onAbort,locateFile
  # (.NET declares what a browser doesn't have, sockets say, and never calls it)
  -sERROR_ON_UNDEFINED_SYMBOLS=0 -Wno-undefined
  "SHELL:--js-library \"${fx_runtime}/pal_random.lib.js\"")

file(GLOB_RECURSE fx_project_files CONFIGURE_DEPENDS "${FALCON_WEB_PROJECT}/Assets/*" "${FALCON_WEB_PROJECT}/Scenes/*.fpak"
  "${FALCON_WEB_PROJECT}/Scenes/*.fvt" "${FALCON_WEB_PROJECT}/Scenes/*.json")
add_custom_command(
  OUTPUT "${CMAKE_BINARY_DIR}/bin/game.pack"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bin"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/web/pack_game.py" "${FALCON_WEB_PROJECT}" "${CMAKE_BINARY_DIR}/bin"
  DEPENDS ${fx_project_files} "${FALCON_WEB_PROJECT}/project.falcon" "${CMAKE_SOURCE_DIR}/tools/web/pack_game.py"
  COMMENT "The project's files for the page"
  VERBATIM)
add_custom_command(
  OUTPUT "${CMAKE_BINARY_DIR}/bin/index.html" "${CMAKE_BINARY_DIR}/bin/isolate.js"
  COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/index.html" "${CMAKE_CURRENT_SOURCE_DIR}/isolate.js" "${CMAKE_BINARY_DIR}/bin"
  DEPENDS index.html isolate.js
  VERBATIM)
add_custom_target(falcon_web_page ALL DEPENDS falcon_web "${CMAKE_BINARY_DIR}/bin/game.pack" "${CMAKE_BINARY_DIR}/bin/index.html")
