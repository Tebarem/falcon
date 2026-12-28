# Box3D (alpha, pinned): physics. A static C17 library; asserts follow the config.
#
# On Windows it can step on the GPU (engine/physics/gpu, D3D12 compute; off unless a world asks for it):
# cmake/patches/box3d-gpu.patch gives Box3D the hooks, and its shaders are compiled to DXIL here and embedded.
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

# (after FalconShaders.cmake, which finds DXC)
function(falcon_box3d_gpu)
  if(NOT WIN32)
    return()
  endif()
  set(dir "${CMAKE_SOURCE_DIR}/engine/physics/gpu")
  set(out_dir "${CMAKE_BINARY_DIR}/gen/physics_shaders")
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
        -profile sm_6_0 -O3 -warnings-disable 39001,30081 -dxc-path "${FALCON_DXC_DIR}"
        -source-embed-style u32 -source-embed-name k_${entry} -o "${header}"
      DEPENDS "${source}" "${dir}/shaders/physics_types.slang" "${dir}/shaders/contact_constraints.slang"
        "${dir}/shaders/hulls.slang" "${dir}/shaders/finished_bodies.slang"
      COMMENT "slang physics ${entry}"
      VERBATIM)
    list(APPEND headers "${header}")
    string(APPEND all "#include \"${entry}.h\"\n")
  endforeach()
  file(MAKE_DIRECTORY "${out_dir}")
  file(CONFIGURE OUTPUT "${out_dir}/physics_shaders.h" CONTENT "${all}" @ONLY)

  # (in Box3D's own library: gpu_world.c sees its structs, and its export allows no other target)
  target_sources(box3d PRIVATE "${dir}/gpu_world.c" "${dir}/gpu_device_d3d12.cpp")
  add_custom_target(falcon_physics_shaders DEPENDS ${headers})
  add_dependencies(box3d falcon_physics_shaders)
  target_compile_definitions(box3d PUBLIC BOX3D_GPU)
  target_include_directories(box3d PRIVATE "${out_dir}")
  target_link_libraries(box3d PUBLIC d3d12 dxgi dxguid)
endfunction()
