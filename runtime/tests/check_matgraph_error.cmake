# A broken graph: `falcon matgraph info` exits EXPECT_EXIT (1: graph errors) and its output matches
# EXPECT (a regex naming the node).
#   cmake -DFALCON=<falcon> -DGRAPH=<file> -DEXPECT_EXIT=1 -DEXPECT=<regex> -P check_matgraph_error.cmake
execute_process(COMMAND "${FALCON}" matgraph info "${GRAPH}"
  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
string(APPEND out "${err}")
if(NOT "${rc}" STREQUAL "${EXPECT_EXIT}")
  message(FATAL_ERROR "falcon matgraph info exited ${rc}, expected ${EXPECT_EXIT}:\n${out}")
endif()
if(NOT "${out}" MATCHES "${EXPECT}")
  message(FATAL_ERROR "the output does not match '${EXPECT}':\n${out}")
endif()
