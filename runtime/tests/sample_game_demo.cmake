# The sample game on its own, playing itself (its Scripts/Demo.cs): a run with seed 1 at 16 times
# real time, which the game leaves UNTIL seconds in. It must end well, log no error and reach
# that point; the run's lines (each with a checksum of the simulation) go to OUT, for comparing
# two runs.
#   cmake -DFALCON=<falcon> -DPROJECT=<dir> -DUNTIL=<seconds> -DOUT=<file> -P sample_game_demo.cmake
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E env DRONEFALL_DEMO=16 DRONEFALL_SEED=1 DRONEFALL_DEMO_UNTIL=${UNTIL}
          "${FALCON}" --hidden --project "${PROJECT}" --frames 1000000
  OUTPUT_VARIABLE log ERROR_VARIABLE log RESULT_VARIABLE result)
message("${log}")
if(NOT result EQUAL 0)
  message(FATAL_ERROR "sample game: exit ${result}")
endif()
string(REGEX REPLACE "ERROR: SymInitialize FAILED[^\n]*" "" log "${log}")  # (AMD's driver, starting beside others)
if(log MATCHES "ERROR: [^\n]*")
  message(FATAL_ERROR "sample game: ${CMAKE_MATCH_0}")
endif()
if(NOT log MATCHES "Dronefall: demo left at ${UNTIL} s")
  message(FATAL_ERROR "sample game: the run did not reach ${UNTIL} s")
endif()
string(REGEX MATCHALL "Dronefall: demo [0-9]+ s: [^\r\n]*" lines "${log}")
list(LENGTH lines count)
if(count LESS 2)
  message(FATAL_ERROR "sample game: ${count} lines of the run")
endif()
list(JOIN lines "\n" text)
file(WRITE "${OUT}" "${text}\n")
