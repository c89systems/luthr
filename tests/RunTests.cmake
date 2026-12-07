cmake_minimum_required(VERSION 3.25)

function(run_ctest)
  execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${build_dir}"
    --parallel 1 --stop-on-failure --no-tests=error ${ARGN} COMMAND_ERROR_IS_FATAL ANY)
endfunction()

set(exclude "^(demo_network|performance_gate)$")
if(release_matrix)
  set(exclude "^(demo_network|install|lifecycle|performance_gate)$")
endif()
run_ctest(-LE "${exclude}" --output-on-failure)
if(performance_gate)
  run_ctest(-L "^performance_gate$" --verbose)
endif()
