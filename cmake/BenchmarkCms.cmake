# Use the existing GC probe with static Luthr in both executables.
set(cms_sources "${PROJECT_SOURCE_DIR}/tests/e2e")
foreach(mode IN ITEMS control profile)
  set(program scheduled_gc_${mode})
  if(BUILD_TESTING)
    luthr_test_program(${program} "${cms_sources}/scheduled.c")
  else()
    add_executable(${program} EXCLUDE_FROM_ALL "${cms_sources}/scheduled.c")
    if(COMMAND luthr_local_runtime)
      luthr_local_runtime(${program})
    endif()
  endif()
  target_sources(${program} PRIVATE "${cms_sources}/native.c"
    "${PROJECT_SOURCE_DIR}/src/cpu_capacity.c")
  set_target_properties(${program} PROPERTIES C_STANDARD 99)
  target_compile_options(${program} PRIVATE -Wall -Wextra -Werror)
  target_compile_definitions(${program} PRIVATE LUTHR_BENCH_SCHEDULER)
  target_link_options(${program} PRIVATE -Wl,--export-dynamic)
  target_link_libraries(${program} PRIVATE luthr_static)
endforeach()

function(luthr_wrap_gc target)
  foreach(symbol IN ITEMS luaW_stop luaW_start luaW_armtrace luaW_heapenter
      luaW_collectenter luaW_trycollectenter luaW_heapleave luaAL_realloc
      luaC_publishtraceplan luaC_initialtrace luaC_beginsweep luaC_endsweep
      luaC_step luaC_userstep luaC_fullgc luaC_syncbarrier luaC_publish luaC_drainbarriers luaC_reclaim
      luaM_reclaimpages luaQ_wait luaQ_waitcarrier luaC_assistreclaim luaW_waitcollector luaCT_pause
      luaC_tracebatch luaC_scantrace luaC_assisttrace luaC_polltrace luaC_snapshot luaC_checksnapshot luaC_finishtrace
      luaC_sweepbatch luaC_sweeppayload luaSC_collectidle luaC_scansweep luaC_pollsweep luaC_assistsweep
      luaC_runfinalizers luaQ_wake)
    target_link_options(${target} PRIVATE "-Wl,--wrap=${symbol}")
  endforeach()
endfunction()

target_sources(scheduled_gc_profile PRIVATE "${cms_sources}/gc_probe.c")
target_compile_definitions(scheduled_gc_profile PRIVATE LUTHR_BENCH_GC_PROBE)
luthr_wrap_gc(scheduled_gc_profile)
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
  add_custom_target(benchmark_cms
    COMMAND "${Python3_EXECUTABLE}" -I -B "${cms_sources}/cms.py"
      --control "$<TARGET_FILE:scheduled_gc_control>"
      --profile "$<TARGET_FILE:scheduled_gc_profile>"
      --build-type "$<CONFIG>"
      --output "${PROJECT_BINARY_DIR}/benchmarks/cms"
    DEPENDS scheduled_gc_control scheduled_gc_profile
    VERBATIM USES_TERMINAL)
endif()
