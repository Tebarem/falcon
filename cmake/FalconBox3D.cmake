# Box3D (alpha, pinned): physics. A static C17 library; asserts follow the config.
#
# It can step on the GPU (engine/physics/gpu; off unless a world asks for it): with D3D12 on Windows, on the renderer's
# device elsewhere. cmake/patches/box3d-gpu.patch gives Box3D the hooks, and the shaders are compiled here and embedded.
# Without BOX3D_GPU the hooks are nothing, and Box3D is the same as unpatched.
#
# The pristine submodule is never modified: it is copied into the build tree, patched there, and copied again
# whenever its revision or the patch changes.

set(FX_BOX3D_SOURCE "${CMAKE_SOURCE_DIR}/external/box3d")
# (a worktree may link to another checkout's submodules: file(COPY) would copy the link itself)
file(REAL_PATH "${FX_BOX3D_SOURCE}" FX_BOX3D_SOURCE)
set(FX_BOX3D_PATCH "${CMAKE_SOURCE_DIR}/cmake/patches/box3d-gpu.patch")
set(FX_BOX3D_ROOT "${CMAKE_BINARY_DIR}/_deps/box3d-falcon")
set(FX_BOX3D_STAMP "${FX_BOX3D_ROOT}/.falcon-stamp")

execute_process(
  COMMAND git -C "${FX_BOX3D_SOURCE}" rev-parse HEAD
  OUTPUT_VARIABLE fx_box3d_rev OUTPUT_STRIP_TRAILING_WHITESPACE
  COMMAND_ERROR_IS_FATAL ANY)
file(SHA256 "${FX_BOX3D_PATCH}" fx_box3d_patch_hash)
set(fx_box3d_stamp_expected "${fx_box3d_rev}-${fx_box3d_patch_hash}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FX_BOX3D_PATCH}")

set(fx_box3d_stamp_current "")
if(EXISTS "${FX_BOX3D_STAMP}")
  file(READ "${FX_BOX3D_STAMP}" fx_box3d_stamp_current)
endif()
if(NOT fx_box3d_stamp_current STREQUAL fx_box3d_stamp_expected)
  message(STATUS "Falcon: preparing patched Box3D (${fx_box3d_rev})")
  file(REMOVE_RECURSE "${FX_BOX3D_ROOT}")
  file(COPY "${FX_BOX3D_SOURCE}/" DESTINATION "${FX_BOX3D_ROOT}/box3d" PATTERN ".git" EXCLUDE)
  # git apply resolves paths against the enclosing repository, so give the copy its own.
  execute_process(COMMAND git init -q WORKING_DIRECTORY "${FX_BOX3D_ROOT}/box3d" COMMAND_ERROR_IS_FATAL ANY)
  execute_process(
    COMMAND git apply -p1 --whitespace=nowarn --ignore-whitespace "${FX_BOX3D_PATCH}"
    WORKING_DIRECTORY "${FX_BOX3D_ROOT}/box3d"
    RESULT_VARIABLE fx_apply_result)
  if(NOT fx_apply_result EQUAL 0)
    message(FATAL_ERROR "Failed to apply ${FX_BOX3D_PATCH} to ${fx_box3d_rev}")
  endif()
  file(WRITE "${FX_BOX3D_STAMP}" "${fx_box3d_stamp_expected}")
endif()

set(BOX3D_VALIDATE OFF CACHE BOOL "" FORCE)
add_subdirectory("${FX_BOX3D_ROOT}/box3d" "${CMAKE_BINARY_DIR}/_deps/box3d" EXCLUDE_FROM_ALL)

# (after FalconShaders.cmake, which finds DXC and has falcon_shaderc's options)
option(FALCON_PORTABLE_PHYSICS "Physics on the GPU through the renderer's device on Windows too, not through D3D12 (to try it)" OFF)
function(falcon_box3d_gpu)
  set(dir "${CMAKE_SOURCE_DIR}/engine/physics/gpu")
  set(out_dir "${CMAKE_BINARY_DIR}/gen/physics_shaders")
  file(MAKE_DIRECTORY "${out_dir}")
  target_compile_definitions(box3d PUBLIC BOX3D_GPU)
  if(WIN32 AND NOT FALCON_PORTABLE_PHYSICS)
    fx_physics_d3d12("${dir}" "${out_dir}")
  else()
    target_compile_definitions(box3d PUBLIC FALCON_PORTABLE_PHYSICS)
    fx_physics_portable("${dir}" "${out_dir}")
  endif()
endfunction()

# (in Box3D's own library, both: gpu_world.c sees its structs, and its export allows no other target)
function(fx_physics_d3d12 dir out_dir)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${dir}/gpu_device.h")

  # GPU_KERNELS in gpu_device.h is the list: X(file, entry).
  file(READ "${dir}/gpu_device.h" device_header)
  string(REGEX MATCHALL "X\\([a-z_]+, [A-Za-z]+\\)" kernels "${device_header}")
  list(REMOVE_ITEM kernels "X(file, entry)")  # (the enum's own X)
  set(all "// The physics kernels' DXIL (cmake/FalconBox3D.cmake)\n#include <stdint.h>\n")
  set(headers)
  foreach(kernel IN LISTS kernels)
    string(REGEX MATCH "X\\(([a-z_]+), ([A-Za-z]+)\\)" _ "${kernel}")
    set(source "${dir}/shaders/${CMAKE_MATCH_1}.slang")
    set(entry "${CMAKE_MATCH_2}")
    set(header "${out_dir}/${entry}.h")
    add_custom_command(
      OUTPUT "${header}"
      COMMAND "${FALCON_SLANG_ROOT}/bin/slangc" "${source}" -entry ${entry} -stage compute -target dxil
        -profile sm_6_0 -O3 -fp-mode precise -warnings-disable 39001,30081 -dxc-path "${FALCON_DXC_DIR}"
        -source-embed-style u32 -source-embed-name k_${entry} -o "${header}"
      DEPENDS "${source}" "${dir}/shaders/det_math.slang" "${dir}/shaders/physics_types.slang"
        "${dir}/shaders/contact_emit.slang" "${dir}/shaders/contact_constraints.slang"
        "${dir}/shaders/hulls.slang" "${dir}/shaders/finished_bodies.slang"
      COMMENT "slang physics ${entry}"
      VERBATIM)
    list(APPEND headers "${header}")
    string(APPEND all "#include \"${entry}.h\"\n")
  endforeach()
  file(CONFIGURE OUTPUT "${out_dir}/physics_shaders.h" CONTENT "${all}" @ONLY)

  target_sources(box3d PRIVATE "${dir}/gpu_world.c" "${dir}/gpu_device_d3d12.cpp")
  add_custom_target(falcon_physics_shaders DEPENDS ${headers})
  add_dependencies(box3d falcon_physics_shaders)
  target_include_directories(box3d PRIVATE "${out_dir}")
  target_link_libraries(box3d PUBLIC d3d12 dxgi dxguid)
endfunction()

# Each file of kernels to a header, by falcon_shaderc --kernels: WGSL for a browser, SPIR-V and MSL elsewhere.
function(fx_physics_portable dir out_dir)
  set(files det_math_test upload_physics freeze_bodies sort_tiles broad_narrow narrow_phase tile_solver boundary_solver
    finish_step sweep_bodies find_islands)
  if(EMSCRIPTEN)
    set(language --wgsl 1)
    set(device "${dir}/gpu_device_webgpu.cpp")
  else()
    set(language --msl-dir "${CMAKE_BINARY_DIR}/msl")
    set(device "${dir}/gpu_device_sdl.cpp")
  endif()
  set(all "// The physics kernels (cmake/FalconBox3D.cmake)\n")
  set(headers)
  foreach(file IN LISTS files)
    set(header "${out_dir}/${file}.kernels.h")
    add_custom_command(
      OUTPUT "${header}"
      COMMAND falcon_shaderc --root "${dir}/shaders" --source "${file}.slang" ${language} --kernels "${header}" --depfile "${header}.d"
      DEPENDS falcon_shaderc "${dir}/shaders/${file}.slang"
      DEPFILE "${header}.d"
      COMMENT "slang physics ${file}"
      VERBATIM)
    list(APPEND headers "${header}")
    string(APPEND all "#include \"${file}.kernels.h\"\n")
  endforeach()
  file(CONFIGURE OUTPUT "${out_dir}/physics_kernels.h" CONTENT "${all}" @ONLY)
  target_sources(box3d PRIVATE "${dir}/gpu_world.c" "${dir}/gpu_device_recorded.cpp" "${device}")
  add_custom_target(falcon_physics_shaders DEPENDS ${headers})
  add_dependencies(box3d falcon_physics_shaders)
  target_include_directories(box3d PRIVATE "${out_dir}" "${dir}")
  # (its headers and options by hand: Box3D's export allows no other target. Who links Box3D links SDL)
  target_include_directories(box3d PRIVATE $<TARGET_PROPERTY:SDL3::Headers,INTERFACE_INCLUDE_DIRECTORIES>)
  target_compile_definitions(box3d PRIVATE SDL_FALCON_STATIC)
  if(EMSCRIPTEN)
    target_compile_options(box3d PRIVATE --use-port=emdawnwebgpu)
  endif()
endfunction()
