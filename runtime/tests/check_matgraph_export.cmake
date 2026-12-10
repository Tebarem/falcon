# The files of a matgraph export of a sample: <NAME>.fmat naming the five maps the sample connects.
#   cmake -DDIR=<folder> -DNAME=<base> -P check_matgraph_export.cmake
foreach(f ${NAME}.fmat ${NAME}_baseColor.png ${NAME}_normal.png ${NAME}_metallicRoughness.png
          ${NAME}_occlusion.png ${NAME}_height.png)
  if(NOT EXISTS "${DIR}/${f}")
    message(FATAL_ERROR "missing ${DIR}/${f}")
  endif()
endforeach()
file(READ "${DIR}/${NAME}.fmat" fmat)
foreach(slot baseColor normal metallicRoughness occlusion)
  if(NOT "${fmat}" MATCHES "\"${slot}\": \"${NAME}_${slot}.png\"")
    message(FATAL_ERROR "${NAME}.fmat does not reference ${NAME}_${slot}.png:\n${fmat}")
  endif()
endforeach()
if(NOT "${fmat}" MATCHES "\"height\": \"${NAME}_height.png\"")
  message(FATAL_ERROR "${NAME}.fmat does not reference ${NAME}_height.png")
endif()
