# The pristine reference is Lua itself, never a downstream stack dependency.
include("${PROJECT_SOURCE_DIR}/cmake/LuaReference.cmake")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${reference_archive}" "${suite_archive}")

set(reference_dir "${CMAKE_CURRENT_BINARY_DIR}/upstream/lua-5.5.1/src")
luthr_extract_archive("${reference_archive}" "${reference_digest}" "${CMAKE_CURRENT_BINARY_DIR}/upstream")
file(GLOB reference_sources CONFIGURE_DEPENDS "${reference_dir}/*.c")
list(REMOVE_ITEM reference_sources "${reference_dir}/lua.c" "${reference_dir}/luac.c")
if(luthr_time_define)
  set_source_files_properties("${reference_dir}/loslib.c" PROPERTIES
    COMPILE_DEFINITIONS "${luthr_time_define}")
endif()
add_library(upstream_lua_objects OBJECT ${reference_sources})
set_target_properties(upstream_lua_objects PROPERTIES
  C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(upstream_lua_objects PRIVATE ${luthr_os_define})
target_include_directories(upstream_lua_objects PUBLIC "${reference_dir}")
target_link_libraries(upstream_lua_objects PUBLIC ${luthr_system_libs})
# Match Luthr's linkage for timings. The upstream tools also use the objects
# directly so luac can call private Lua functions.
add_library(upstream_lua_reference SHARED)
target_link_libraries(upstream_lua_reference PUBLIC upstream_lua_objects)
luthr_test_program(upstream_lua "${reference_dir}/lua.c")
luthr_test_program(upstream_luac "${reference_dir}/luac.c")
foreach(program IN ITEMS upstream_lua upstream_luac)
  set_target_properties(${program} PROPERTIES C_STANDARD 99)
  target_compile_definitions(${program} PRIVATE ${luthr_os_define})
  target_link_libraries(${program} PRIVATE upstream_lua_objects)
endforeach()
if(APPLE)
  set(LUTHR_REFERENCE_READLINE "$ENV{LUTHR_REFERENCE_READLINE}" CACHE FILEPATH
    "GNU Readline dylib used by the pristine Lua test executable")
  if(LUTHR_REFERENCE_READLINE)
    if(NOT EXISTS "${LUTHR_REFERENCE_READLINE}")
      message(FATAL_ERROR "Reference Readline library not found: ${LUTHR_REFERENCE_READLINE}")
    endif()
    target_compile_definitions(upstream_lua PRIVATE
      LUA_READLINELIB="${LUTHR_REFERENCE_READLINE}")
  else()
    target_compile_definitions(upstream_lua PRIVATE LUA_READLINELIB="libreadline.dylib")
  endif()
endif()

if(APPLE)
  set(export_dynamic "LINKER:-export_dynamic")
else()
  set(export_dynamic "LINKER:--export-dynamic")
endif()
target_link_options(upstream_lua PRIVATE "${export_dynamic}")
if(LUTHR_TARGET MATCHES "-linux-gnu$")
  # glibc's clone3 fallback can leave ENOSYS alongside a valid wait status.
  # Adapt the reference CLI used by the compatibility suite. The benchmark
  # reference library and the vendored Lua sources remain pristine.
  target_sources(upstream_lua PRIVATE reference_process_status.c)
  target_link_options(upstream_lua PRIVATE "LINKER:--wrap=system")
endif()

foreach(runtime IN ITEMS upstream luthr)
  luthr_test_program(benchmark_${runtime} benchmark_host.c)
  set_target_properties(benchmark_${runtime} PROPERTIES C_STANDARD 99)
  target_compile_options(benchmark_${runtime} PRIVATE -Wall -Wextra -Werror)
  target_include_directories(benchmark_${runtime} BEFORE PRIVATE "${reference_dir}")
  target_link_options(benchmark_${runtime} PRIVATE "${export_dynamic}")
  if(runtime STREQUAL "upstream")
    target_link_libraries(benchmark_${runtime} PRIVATE upstream_lua_reference)
  else()
    target_link_libraries(benchmark_${runtime} PRIVATE luthr_shared)
  endif()
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  foreach(runtime IN ITEMS upstream luthr sweep upstream_waits luthr_waits)
    luthr_test_program(embed_${runtime} embed.c)
    set_target_properties(embed_${runtime} PROPERTIES C_STANDARD 99)
    target_compile_options(embed_${runtime} PRIVATE -Wall -Wextra -Werror)
    target_link_libraries(embed_${runtime} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    if(runtime STREQUAL "sweep")
      target_compile_definitions(embed_sweep PRIVATE EMBED_SWEEP)
      target_link_options(embed_sweep PRIVATE "-Wl,--wrap=luaC_scansweep")
      target_link_libraries(embed_sweep PRIVATE luthr_static)
      continue()
    endif()
    target_include_directories(embed_${runtime} BEFORE PRIVATE "${reference_dir}")
    if(runtime MATCHES "_waits$")
      target_compile_definitions(embed_${runtime} PRIVATE EMBED_WAITS)
      set_target_properties(embed_${runtime} PROPERTIES EXCLUDE_FROM_ALL TRUE)
    endif()
    if(runtime MATCHES "^upstream")
      target_link_libraries(embed_${runtime} PRIVATE upstream_lua_reference)
    else()
      target_compile_definitions(embed_${runtime} PRIVATE EMBED_SDK)
      target_link_libraries(embed_${runtime} PRIVATE luthr_shared)
    endif()
  endforeach()
  function(embed_case runtime op mode readers updates)
    set(test "embed_${runtime}_${op}_${mode}_${readers}_${updates}")
    add_test(NAME "${test}" COMMAND embed_${runtime} "${CMAKE_CURRENT_SOURCE_DIR}/embed.lua"
      "${op}" "${mode}" "${readers}" 1200 64 1 "${updates}" 1 generational)
    set_tests_properties("${test}" PROPERTIES LABELS "runtime;benchmark;memcheck" TIMEOUT 60)
    if(NOT CMAKE_CROSSCOMPILING_EMULATOR AND NOT runtime STREQUAL "sweep")
      set_property(TEST "${test}" APPEND PROPERTY LABELS smoke)
    endif()
    if(runtime STREQUAL "luthr")
      set_property(TEST "${test}" APPEND PROPERTY LABELS parallel)
    endif()
  endfunction()
  foreach(runtime IN ITEMS upstream luthr)
    embed_case(${runtime} eager fresh 1 0)
    embed_case(${runtime} lazy separate 2 0)
    embed_case(${runtime} lookup fresh 3 3)
    embed_case(${runtime} lookup reuse 1 3)
  endforeach()
  foreach(mode IN ITEMS idle registered per-thread)
    embed_case(luthr lookup ${mode} 3 3)
  endforeach()
  embed_case(luthr eager registered 3 3)
  embed_case(luthr lazy registered 3 3)
  embed_case(sweep eager fresh 1 0)
  if(NOT CMAKE_CROSSCOMPILING_EMULATOR AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND NOT LUTHR_THREAD_SANITIZER)
    add_test(NAME embed_runner COMMAND "${Python3_EXECUTABLE}" -I -B
      "${CMAKE_CURRENT_SOURCE_DIR}/test_embed.py" "$<TARGET_FILE_DIR:embed_luthr>"
      "$<TARGET_FILE:luthr_shared>" "$<TARGET_FILE:upstream_lua_reference>")
    set_tests_properties(embed_runner PROPERTIES LABELS "benchmark" TIMEOUT 60)
    add_custom_target(benchmark_embed
      COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/embed.py"
        "$<TARGET_FILE_DIR:embed_luthr>" "$<TARGET_FILE:luthr_shared>"
        "$<TARGET_FILE:upstream_lua_reference>" "${PROJECT_BINARY_DIR}/benchmarks/embed"
        "${CMAKE_BUILD_TYPE}" "${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}"
      DEPENDS embed_luthr embed_upstream embed_sweep embed_luthr_waits embed_upstream_waits
      VERBATIM USES_TERMINAL)
  endif()
endif()

foreach(runtime IN ITEMS upstream luthr)
  luthr_test_program(parallel_${runtime} parallel.c)
  target_sources(parallel_${runtime} PRIVATE "${PROJECT_SOURCE_DIR}/src/cpu_capacity.c")
  set_target_properties(parallel_${runtime} PROPERTIES C_STANDARD 99)
  target_compile_options(parallel_${runtime} PRIVATE -Wall -Wextra -Werror)
  target_include_directories(parallel_${runtime} BEFORE PRIVATE "${reference_dir}")
  target_link_libraries(parallel_${runtime} PRIVATE Threads::Threads)
  if(runtime STREQUAL "upstream")
    target_link_libraries(parallel_${runtime} PRIVATE upstream_lua_reference)
    set(workers 1)
  else()
    target_compile_definitions(parallel_${runtime} PRIVATE LUTHR_BENCH_SHARED_VM)
    target_link_libraries(parallel_${runtime} PRIVATE luthr_shared)
    set(workers 2)
  endif()
  foreach(workload IN ITEMS integers independent_tables shared_table shared_hash shared_growth shared_reads closures allocation_gc)
    foreach(collector IN ITEMS incremental generational)
      add_test(NAME lua_parallel_${runtime}_${workload}_${collector}
        COMMAND parallel_${runtime} "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
          "${workload}" "${collector}" "${workers}" 8 256 2 1)
      set_tests_properties(lua_parallel_${runtime}_${workload}_${collector}
        PROPERTIES LABELS "runtime;benchmark;memcheck" TIMEOUT 30)
      if(runtime STREQUAL "luthr")
        set_property(TEST lua_parallel_${runtime}_${workload}_${collector}
          APPEND PROPERTY LABELS parallel)
      endif()
    endforeach()
  endforeach()
endforeach()

set(callback_workloads lua_callback native_callbacks native_callbacks_local native_direct
  native_direct_local native_leaf native_stack native_identity
  native_scalar native_scalar_direct native_protected native_records native_streaming)
set(scheduled_workloads integers wrapped_yields independent_tables small_shared_arrays mixed_records shared_table shared_hash
  shared_growth shared_array_growth shared_sparse_growth shared_isolated_growth shared_reads shared_named_reads closures chunk_loads
  allocation_gc ${callback_workloads})
foreach(runtime IN ITEMS upstream luthr embedded)
  luthr_test_program(scheduled_${runtime} scheduled.c)
  target_sources(scheduled_${runtime} PRIVATE native.c "${PROJECT_SOURCE_DIR}/src/cpu_capacity.c")
  set_target_properties(scheduled_${runtime} PROPERTIES C_STANDARD 99)
  target_compile_options(scheduled_${runtime} PRIVATE -Wall -Wextra -Werror)
  target_include_directories(scheduled_${runtime} BEFORE PRIVATE "${reference_dir}")
  if(runtime STREQUAL "luthr")
    target_compile_definitions(scheduled_${runtime} PRIVATE LUTHR_BENCH_SCHEDULER)
    target_link_libraries(scheduled_${runtime} PRIVATE luthr_shared)
    set(scheduled_slots 2)
    set(scheduled_native 1)
  else()
    set(scheduled_slots 1)
    set(scheduled_native 0)
    if(runtime STREQUAL "upstream")
      target_link_options(scheduled_${runtime} PRIVATE "${export_dynamic}")
      target_link_libraries(scheduled_${runtime} PRIVATE upstream_lua_reference)
    else()
      target_link_libraries(scheduled_${runtime} PRIVATE luthr_shared)
    endif()
  endif()
  set(workloads "${scheduled_workloads}")
  if(runtime STREQUAL "embedded")
    set(workloads mixed_records ${callback_workloads})
  endif()
  foreach(workload IN LISTS workloads)
    foreach(collector IN ITEMS incremental generational)
      add_test(NAME lua_scheduled_${runtime}_${workload}_${collector}
        COMMAND scheduled_${runtime} "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
          "${workload}" "${collector}" "${scheduled_slots}" "${scheduled_native}"
          8 256 2 1 1000)
      set_tests_properties(lua_scheduled_${runtime}_${workload}_${collector}
        PROPERTIES LABELS "runtime;benchmark;memcheck" TIMEOUT 30)
      if(runtime STREQUAL "luthr")
        set_property(TEST lua_scheduled_${runtime}_${workload}_${collector}
          APPEND PROPERTY LABELS parallel)
      endif()
    endforeach()
  endforeach()
endforeach()

foreach(slots IN ITEMS 1 3)
  add_test(NAME lua_scheduled_cms_growth_automatic_${slots}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/cms.lua"
      growth automatic "${slots}" 1 8 4096 1 1 0
      default-allocator hash-seed=21)
  set_tests_properties(lua_scheduled_cms_growth_automatic_${slots}
    PROPERTIES LABELS "runtime;parallel;memcheck" TIMEOUT 30)
endforeach()

foreach(collector IN ITEMS incremental generational)
  add_test(NAME lua_scheduled_luthr_shared_array_blocks_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
      shared_array_growth "${collector}" 4 4 8 4096 3 1 0
      default-allocator hash-seed=38407)
  set_tests_properties(lua_scheduled_luthr_shared_array_blocks_${collector}
    PROPERTIES LABELS "runtime;parallel" TIMEOUT 30)
  add_test(NAME lua_scheduled_luthr_shared_sparse_pages_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
      shared_sparse_growth "${collector}" 4 4 8 16000 3 1 0
      default-allocator hash-seed=38407)
  set_tests_properties(lua_scheduled_luthr_shared_sparse_pages_${collector}
    PROPERTIES LABELS "runtime;parallel" TIMEOUT 30)
  add_test(NAME lua_scheduled_luthr_shared_isolated_ranges_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
      shared_isolated_growth "${collector}" 4 4 8 8192 3 1 0
      default-allocator hash-seed=38407)
  set_tests_properties(lua_scheduled_luthr_shared_isolated_ranges_${collector}
    PROPERTIES LABELS "runtime;parallel" TIMEOUT 30)
endforeach()

foreach(runtime IN ITEMS upstream luthr)
  foreach(collector IN ITEMS incremental generational)
    if(runtime STREQUAL "upstream")
      set(finalizer_slots 1)
      set(finalizer_native 0)
    else()
      set(finalizer_slots 4)
      set(finalizer_native 4)
    endif()
    add_test(NAME lua_scheduled_${runtime}_finalizer_order_${collector}
      COMMAND scheduled_${runtime} "${CMAKE_CURRENT_SOURCE_DIR}/finalizers.lua"
        native_finalizer_order "${collector}" "${finalizer_slots}"
        "${finalizer_native}" 1 129 2 0 0)
    set_tests_properties(lua_scheduled_${runtime}_finalizer_order_${collector}
      PROPERTIES LABELS "runtime;memcheck" TIMEOUT 30)
  endforeach()
endforeach()
foreach(collector IN ITEMS incremental generational)
  add_test(NAME lua_scheduled_task_finalizers_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/finalizers.lua"
      native_task_finalizers "${collector}" 4 4 8 1536 2 0 0)
  set_tests_properties(lua_scheduled_task_finalizers_${collector}
    PROPERTIES LABELS "runtime;parallel;memcheck" TIMEOUT 30)
  add_test(NAME lua_scheduled_finalizer_blocked_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/finalizers.lua"
      native_finalizer_blocked "${collector}" 2 2 2 1024 2 0 0)
  set_tests_properties(lua_scheduled_finalizer_blocked_${collector}
    PROPERTIES LABELS "runtime;parallel;memcheck" TIMEOUT 30)
endforeach()

add_test(NAME lua_scheduled_pattern_iterator COMMAND scheduled_luthr
  "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" pattern_iterator generational 4 4
  8 30000 4 1 0 default-allocator hash-seed=38407)
set_tests_properties(lua_scheduled_pattern_iterator PROPERTIES
  LABELS "runtime;parallel" TIMEOUT 90)

foreach(collector IN ITEMS incremental generational)
  add_test(NAME lua_scheduled_shared_reads_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/shared_reads.lua"
      shared_reads "${collector}" 4 0 8 4096 2 1 0)
  set_tests_properties(lua_scheduled_shared_reads_${collector} PROPERTIES
    LABELS "runtime;parallel;memcheck;smoke" TIMEOUT 60)
  add_test(NAME lua_scheduled_short_strings_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/short_strings.lua"
      short_strings "${collector}" 4 0 8 1536 2 1 0)
  set_tests_properties(lua_scheduled_short_strings_${collector} PROPERTIES
    LABELS "runtime;parallel;memcheck" TIMEOUT 60)
  foreach(slots IN ITEMS 1 4)
    add_test(NAME lua_scheduled_retained_chain_${collector}_${slots}
      COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
        retained_chain "${collector}" "${slots}" 1 4 65000 2 1 0)
    set_tests_properties(lua_scheduled_retained_chain_${collector}_${slots}
      PROPERTIES LABELS "runtime;parallel;memcheck" TIMEOUT 90)
  endforeach()
  add_test(NAME lua_scheduled_nursery_cap_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
      independent_tables "${collector}" 8 0 32 18000 2 1 0)
  set_tests_properties(lua_scheduled_nursery_cap_${collector}
    PROPERTIES LABELS "runtime;parallel;memcheck" TIMEOUT 90)
  add_test(NAME lua_scheduled_array_records_${collector}
    COMMAND scheduled_luthr "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
      array_records "${collector}" 4 0 8 2000 2 1 0)
  set_tests_properties(lua_scheduled_array_records_${collector}
    PROPERTIES LABELS "runtime;parallel;memcheck" TIMEOUT 30)
endforeach()

# Keep the emulator and its options in one CMake -D argument when expanding
# the benchmark argument lists into commands.
string(REPLACE ";" "\\;" benchmark_runner "${CMAKE_CROSSCOMPILING_EMULATOR}")
set(scheduled_arguments
  "-Dupstream=$<TARGET_FILE:scheduled_upstream>" "-Dluthr=$<TARGET_FILE:scheduled_luthr>"
  "-Dembedded=$<TARGET_FILE:scheduled_embedded>"
  "-Dlibrary=$<TARGET_FILE:luthr_shared>" "-Dsource_dir=${PROJECT_SOURCE_DIR}"
  "-Dscript=${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
  "-Dtarget=${LUTHR_TARGET}" "-Dconfig=${CMAKE_BUILD_TYPE}"
  "-Dsanitizer=${LUTHR_THREAD_SANITIZER}"
  "-Drunner=${benchmark_runner}"
  "-Dcompiler=${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")

# Diagnostic executables share the exact production objects. Linker wrapping
# adds invocation-local counters only to the probe; the static control exposes
# measurement overhead without changing collector algorithms or public APIs.
if(NOT APPLE)
include("${PROJECT_SOURCE_DIR}/cmake/BenchmarkCms.cmake")
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
  foreach(tasks IN ITEMS 1 2)
    add_test(NAME cms_automatic_slots_${tasks}
      COMMAND "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/cms.py"
        --control "$<TARGET_FILE:scheduled_gc_control>"
        --profile "$<TARGET_FILE:scheduled_gc_profile>"
        --tasks ${tasks} --workload churn --collector incremental --samples 1 --iterations 1024
        --output "${CMAKE_CURRENT_BINARY_DIR}/cms-slots-${tasks}")
    set_tests_properties(cms_automatic_slots_${tasks} PROPERTIES LABELS "runtime;smoke" TIMEOUT 20)
  endforeach()
endif()
luthr_test_program(gc_handoff_probe_test gc_handoff_probe.c)
target_sources(gc_handoff_probe_test PRIVATE gc_probe.c)
set_target_properties(gc_handoff_probe_test PROPERTIES C_STANDARD 99)
target_compile_options(gc_handoff_probe_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(gc_handoff_probe_test PRIVATE luthr_static)
luthr_wrap_gc(gc_handoff_probe_test)
add_test(NAME gc_handoff_probe COMMAND gc_handoff_probe_test)
set_tests_properties(gc_handoff_probe PROPERTIES
  LABELS "runtime;benchmark;parallel;memcheck;gc_profile" TIMEOUT 15)
set(gc_arguments
  "-Dupstream=$<TARGET_FILE:scheduled_upstream>" "-Dshared=$<TARGET_FILE:scheduled_luthr>"
  "-Dcontrol=$<TARGET_FILE:scheduled_gc_control>" "-Dprofile=$<TARGET_FILE:scheduled_gc_profile>"
  "-Dlibrary=$<TARGET_FILE:luthr_static>" "-Dsource_dir=${PROJECT_SOURCE_DIR}"
  "-Dscript=${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
  "-Dtarget=${LUTHR_TARGET}" "-Dconfig=${CMAKE_BUILD_TYPE}"
  "-Dcompiler=${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")
add_custom_target(benchmark_gc
  COMMAND "${CMAKE_COMMAND}" -E env GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0
    "${CMAKE_COMMAND}" ${gc_arguments}
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/gc"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkGc.cmake"
  DEPENDS scheduled_upstream scheduled_luthr scheduled_gc_control scheduled_gc_profile
  VERBATIM USES_TERMINAL)
foreach(collector IN ITEMS incremental generational)
  foreach(mode IN ITEMS running stopped)
    set(extra)
    if(mode STREQUAL "stopped")
      set(extra stopped)
    endif()
    add_test(NAME gc_probe_${collector}_${mode} COMMAND scheduled_gc_profile
      "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" independent_tables
      "${collector}" 2 1 8 4096 1 0 0 ${extra})
    set_tests_properties(gc_probe_${collector}_${mode} PROPERTIES
      LABELS "runtime;benchmark;parallel;memcheck;gc_profile" TIMEOUT 30)
  endforeach()
endforeach()
add_test(NAME gc_probe_fanout COMMAND scheduled_gc_profile
  "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" independent_tables
  incremental 8 1 32 5000 1 0 0)
set_tests_properties(gc_probe_fanout PROPERTIES
  LABELS "runtime;benchmark;parallel;memcheck;gc_profile" TIMEOUT 30)
add_test(NAME gc_allocation_bound COMMAND "${CMAKE_COMMAND}"
  "-Dprogram=$<TARGET_FILE:scheduled_gc_control>"
  "-Drunner=${CMAKE_CROSSCOMPILING_EMULATOR}"
  "-Dscript=${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/GcAllocationBound.cmake")
set_tests_properties(gc_allocation_bound PROPERTIES
  LABELS "runtime;parallel;benchmark" TIMEOUT 120)
add_test(NAME gc_allocation_bound_extended COMMAND "${CMAKE_COMMAND}"
  "-Dprogram=$<TARGET_FILE:scheduled_gc_control>"
  "-Drunner=${CMAKE_CROSSCOMPILING_EMULATOR}"
  "-Dscript=${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" -Diterations=80000
  -P "${CMAKE_CURRENT_SOURCE_DIR}/GcAllocationBound.cmake")
set_tests_properties(gc_allocation_bound_extended PROPERTIES
  LABELS "runtime;parallel;benchmark" TIMEOUT 120)
add_test(NAME gc_serial_mixed_records_pacing COMMAND "${CMAKE_COMMAND}"
  "-Dprogram=$<TARGET_FILE:scheduled_gc_profile>"
  "-Dscript=${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/GcSerialPacing.cmake")
set_tests_properties(gc_serial_mixed_records_pacing PROPERTIES
  LABELS "runtime;parallel;benchmark" TIMEOUT 120)
if(NOT CMAKE_CROSSCOMPILING_EMULATOR)
  set_property(TEST gc_allocation_bound gc_serial_mixed_records_pacing
    APPEND PROPERTY LABELS smoke)
endif()
endif()
set(scale_arguments "-Dluthr=$<TARGET_FILE:scheduled_luthr>"
  "-Dlibrary=$<TARGET_FILE:luthr_shared>"
  "-Dscript=${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" "-Drunner=${benchmark_runner}"
  "-Dtarget=${LUTHR_TARGET}" "-Dconfig=${CMAKE_BUILD_TYPE}")
set(scale_dependencies scheduled_luthr)
if(TARGET scheduled_gc_profile)
  list(APPEND scale_arguments "-Dcontrol=$<TARGET_FILE:scheduled_gc_control>"
    "-Dprofile=$<TARGET_FILE:scheduled_gc_profile>")
  list(APPEND scale_dependencies scheduled_gc_control scheduled_gc_profile)
endif()
add_custom_target(benchmark_scale
  COMMAND "${CMAKE_COMMAND}" -E env GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0
    "${CMAKE_COMMAND}" ${scale_arguments}
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/scale"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkScale.cmake"
  DEPENDS ${scale_dependencies} VERBATIM USES_TERMINAL)
if(NOT CMAKE_CROSSCOMPILING_EMULATOR)
  add_test(NAME lua_scale_smoke COMMAND "${CMAKE_COMMAND}" ${scale_arguments}
    -DLUTHR_SCALE_SLOTS=2 -DLUTHR_SCALE_TASKS=8 -DLUTHR_SCALE_COROUTINES=8
    -DLUTHR_SCALE_THREADS=5 -Dsamples=1 -Dwork_divisor=256 -Drequire_thread_fill=ON
    "-Doutput_dir=${CMAKE_CURRENT_BINARY_DIR}/scale-smoke"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkScale.cmake")
  set_tests_properties(lua_scale_smoke PROPERTIES LABELS "runtime;benchmark" TIMEOUT 40)
endif()
add_custom_target(benchmark_scheduler
  COMMAND "${CMAKE_COMMAND}" -E env GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0
    "${CMAKE_COMMAND}" ${scheduled_arguments}
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/scheduler"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkScheduled.cmake"
  DEPENDS scheduled_upstream scheduled_luthr scheduled_embedded VERBATIM USES_TERMINAL)
add_custom_target(benchmark_native
  COMMAND "${CMAKE_COMMAND}" -E env GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0
    "${CMAKE_COMMAND}" ${scheduled_arguments} -Dnative_module=lonejson
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/native"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkScheduled.cmake"
  DEPENDS scheduled_upstream scheduled_luthr scheduled_embedded VERBATIM USES_TERMINAL)
# Only this explicit benchmark configures the external Lua module.
set(pslog_build "${PROJECT_BINARY_DIR}/benchmark-modules/pslog")
add_custom_target(benchmark_pslog
  COMMAND "${CMAKE_COMMAND}" -S "${PROJECT_SOURCE_DIR}/cmake/benchmark-pslog"
    -B "${pslog_build}" -G "${CMAKE_GENERATOR}"
    "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}" "-DLUTHR_TARGET=${LUTHR_TARGET}"
    "-DCPKT_LIFECYCLE_SCRIPTS_DIR=${CPKT_LIFECYCLE_SCRIPTS_DIR}"
    "-DCPKT_DEPENDENCY_CACHE=${cache}" "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    "-DLUA_INCLUDE_DIR=${reference_dir}"
  COMMAND "${CMAKE_COMMAND}" --build "${pslog_build}"
  COMMAND "${CMAKE_COMMAND}" -E env GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0
    "LUA_PATH_5_5=${pslog_build}/modules/?/init.lua"
    "LUA_CPATH_5_5=${pslog_build}/modules/?.so"
    "${CMAKE_COMMAND}" ${scheduled_arguments} -Dnative_module=pslog
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/pslog"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkScheduled.cmake"
  DEPENDS scheduled_upstream scheduled_luthr scheduled_embedded VERBATIM USES_TERMINAL)
foreach(collector IN ITEMS incremental generational)
  add_test(NAME lua_scheduled_short_string_identity_${collector} COMMAND scheduled_luthr
    "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" short_string_identity
    "${collector}" 4 4 8 1024 1 0 0 default-allocator hash-seed=21)
  set_tests_properties(lua_scheduled_short_string_identity_${collector}
    PROPERTIES LABELS "runtime;compatibility;parallel;memcheck" TIMEOUT 60)
  add_test(NAME lua_scheduled_short_string_resize_${collector} COMMAND scheduled_luthr
    "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" short_string_identity
    "${collector}" 4 4 8 4096 1 0 0 default-allocator stopped hash-seed=21)
  set_tests_properties(lua_scheduled_short_string_resize_${collector}
    PROPERTIES LABELS "runtime;compatibility;parallel;memcheck" TIMEOUT 60)
  add_test(NAME lua_scheduled_calendar_${collector} COMMAND scheduled_luthr
    "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" calendar_records
    "${collector}" 4 4 8 2048 1 0 0 default-allocator hash-seed=21)
  set_tests_properties(lua_scheduled_calendar_${collector}
    PROPERTIES LABELS "runtime;compatibility;parallel;memcheck" TIMEOUT 60)
  foreach(workload IN ITEMS protected_scalar protected_state)
    set(test lua_scheduled_${workload}_${collector})
    add_test(NAME ${test} COMMAND scheduled_luthr
      "${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua" "${workload}"
      "${collector}" 4 4 8 2048 1 0 0 default-allocator hash-seed=21)
    set_tests_properties(${test}
      PROPERTIES LABELS "runtime;compatibility;parallel;memcheck" TIMEOUT 60)
  endforeach()
endforeach()

set(parallel_arguments
  "-Dupstream=$<TARGET_FILE:parallel_upstream>" "-Dluthr=$<TARGET_FILE:parallel_luthr>"
  "-Dlibrary=$<TARGET_FILE:luthr_shared>" "-Dsource_dir=${PROJECT_SOURCE_DIR}"
  "-Dscript=${CMAKE_CURRENT_SOURCE_DIR}/parallel.lua"
  "-Dtarget=${LUTHR_TARGET}" "-Dconfig=${CMAKE_BUILD_TYPE}"
  "-Dcompiler=${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")
add_custom_target(benchmark_parallel
  COMMAND "${CMAKE_COMMAND}" -E env GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0
    "${CMAKE_COMMAND}" ${parallel_arguments}
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/parallel"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkParallel.cmake"
  DEPENDS parallel_upstream parallel_luthr VERBATIM USES_TERMINAL)

add_library(compat_fixture MODULE native.c)
set_target_properties(compat_fixture PROPERTIES PREFIX "" SUFFIX ".so" C_STANDARD 99)
if(APPLE)
  target_link_options(compat_fixture PRIVATE "LINKER:-undefined,dynamic_lookup")
endif()
target_include_directories(compat_fixture PRIVATE "${reference_dir}")
target_compile_options(compat_fixture PRIVATE -Wall -Wextra -Werror)

set(demo_dir "${PROJECT_SOURCE_DIR}/demo")
set(skynet_dir "${demo_dir}/skynet")
function(add_demo_case name expected)
  # PASS_REGULAR_EXPRESSION would ignore a nonzero exit after printing the result.
  add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}" -I -B
    "${CMAKE_CURRENT_SOURCE_DIR}/check_demo.py" ${expected}
    ${interpreter_runner} "$<TARGET_FILE:${cli_test_target}>" ${ARGN} "$<TARGET_FILE:compat_fixture>")
  set_tests_properties(${name} PROPERTIES LABELS "runtime;benchmark;parallel;demo_benchmark" TIMEOUT 60)
endfunction()

foreach(case IN ITEMS "1;10;0" "100;10;4950" "1000;2;499500" "10000;10;49995000")
  list(GET case 0 leaves)
  list(GET case 1 batch)
  list(GET case 2 expected)
  add_demo_case(skynet_${leaves} ${expected} -W --max-threads 2
    "${skynet_dir}/luthr/skynet.lua" ${leaves} 1 ${batch})
endforeach()
foreach(case IN ITEMS "big;2;1;3" "big;17;65;611065" "big;101;1;5151"
    "thread_ring;503;1;2" "thread_ring;7;7;1" "thread_ring;7;23;3"
    "ping_pong;2;1;1" "ping_pong;2;1000;1000"
    "bounded_buffer;2;1;3" "bounded_buffer;4;65;33930"
    "snapshot;2;2;536903680" "mandelbrot;32;128;667940"
    "policy_engine;2;2;20041728" "fairness;3;5;120"
    "wakeup_storm;17;3;1326" "allocation_churn;2;2;31494016")
  list(GET case 0 workload)
  list(GET case 1 actors)
  list(GET case 2 steps)
  list(GET case 3 expected)
  add_demo_case(messages_${workload}_${actors}_${steps} ${expected} -E -W --max-threads 2
    "${demo_dir}/common/luthr/messages.lua" ${workload} ${actors} 1 ${steps})
endforeach()
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
  # The packaged interpreter expects the system loader. Demos run directly on
  # the build host, including on hosts without the target toolchain's loader.
  set(demo_cli_target ${cli_test_target})
  if(LUTHR_COMPILER_LAUNCH)
    set(demo_cli_target luthr_test_host)
  endif()
  set(demo_cli "$<TARGET_FILE:${demo_cli_target}>")
  add_test(NAME benchmark_show_data COMMAND "${CMAKE_COMMAND}" -E env --unset=BENCH_SLOTS
    "${demo_cli}" -E "${CMAKE_CURRENT_SOURCE_DIR}/benchmark_show.lua"
    "${PROJECT_SOURCE_DIR}" "${demo_cli}" "${CMAKE_CURRENT_BINARY_DIR}")
  set_tests_properties(benchmark_show_data PROPERTIES LABELS "benchmark;demo_benchmark;smoke" TIMEOUT 15)
  set(skynet_command bash "${skynet_dir}/run.sh" "${demo_cli}" "$<TARGET_FILE:compat_fixture>")
  add_test(NAME benchmark_skynet_harness COMMAND "${CMAKE_COMMAND}" -E env
    --unset=BENCH_SLOTS --unset=SKYNET_SLOTS SKYNET_LEAVES=100 SKYNET_BATCH=1
    SKYNET_SAMPLES=1 SKYNET_RUNTIMES=luthr SKYNET_TIMEOUT=10
    ${skynet_command} "${CMAKE_CURRENT_BINARY_DIR}/skynet-harness")
  set_tests_properties(benchmark_skynet_harness PROPERTIES LABELS "benchmark;demo_benchmark;smoke" TIMEOUT 30)
  if(Python3_VERSION VERSION_GREATER_EQUAL 3.11)
    add_test(NAME skynet_python3
      COMMAND "${Python3_EXECUTABLE}" -E -s -B "${skynet_dir}/python3/test_skynet.py")
    set_tests_properties(skynet_python3 PROPERTIES LABELS "benchmark;demo_benchmark" TIMEOUT 60)
    add_test(NAME messages_suite COMMAND "${Python3_EXECUTABLE}" -I -B
      "${demo_dir}/common/test_suite.py" "${demo_cli}"
      "$<TARGET_FILE:compat_fixture>")
    set_tests_properties(messages_suite PROPERTIES LABELS "benchmark;demo_benchmark" TIMEOUT 120)
  endif()
  add_custom_target(benchmark_skynet
    COMMAND ${skynet_command} "${PROJECT_BINARY_DIR}/benchmarks/skynet"
    DEPENDS ${demo_cli_target} compat_fixture VERBATIM USES_TERMINAL)
  foreach(workload IN ITEMS big thread_ring ping_pong bounded_buffer snapshot mandelbrot
      policy_engine fairness wakeup_storm allocation_churn)
    add_custom_target(benchmark_${workload}
      COMMAND bash "${demo_dir}/${workload}/run.sh" "${demo_cli}"
        "$<TARGET_FILE:compat_fixture>" "${PROJECT_BINARY_DIR}/benchmarks/${workload}"
      DEPENDS ${demo_cli_target} compat_fixture VERBATIM USES_TERMINAL)
  endforeach()
  add_custom_target(benchmark_suite
    COMMAND bash "${demo_dir}/common/suite.sh" "${demo_cli}"
      "$<TARGET_FILE:compat_fixture>" "${PROJECT_BINARY_DIR}/benchmarks"
    DEPENDS ${demo_cli_target} compat_fixture VERBATIM USES_TERMINAL)
endif()

set(suite_source "${CMAKE_CURRENT_BINARY_DIR}/official-source/lua-5.5.1-tests")
luthr_extract_archive("${suite_archive}" "${suite_digest}" "${CMAKE_CURRENT_BINARY_DIR}/official-source")
set(suite_modules "${CMAKE_CURRENT_BINARY_DIR}/official-libs")
foreach(module IN ITEMS lib1 lib11 lib2 lib21 lib2-v2)
  set(module_source "${module}")
  if(module STREQUAL "lib2-v2")
    set(module_source lib22)
  endif()
  add_library(lua_suite_${module} MODULE "${suite_source}/libs/${module_source}.c")
  set_target_properties(lua_suite_${module} PROPERTIES PREFIX "" SUFFIX ".so" OUTPUT_NAME "${module}"
    C_STANDARD 99 LIBRARY_OUTPUT_DIRECTORY "${suite_modules}")
  if(APPLE)
    target_link_options(lua_suite_${module} PRIVATE "LINKER:-undefined,dynamic_lookup")
  endif()
  target_include_directories(lua_suite_${module} PRIVATE "${reference_dir}")
endforeach()
foreach(collector IN ITEMS incremental generational)
  add_test(NAME lua_library_string_lifetime_${collector}
    COMMAND "${CMAKE_COMMAND}" -E env "LUA_CPATH=${suite_modules}/?.so"
      ${CMAKE_CROSSCOMPILING_EMULATOR} "$<TARGET_FILE:luthr_test_host>" -l lib2-v2 -e
      "collectgarbage('${collector}'); for i=1,100 do lib2.newstr(string.rep('x',100)) end; collectgarbage('collect'); keep=setmetatable({}, {__gc=function() keep_string=lib2.newstr(string.rep('y',100)) end}); assert(lib2.id())")
  set_tests_properties(lua_library_string_lifetime_${collector} PROPERTIES
    LABELS "runtime;compatibility;parallel" TIMEOUT 15)
endforeach()
foreach(runtime IN ITEMS upstream luthr)
  if(runtime STREQUAL "upstream")
    set(suite_runtime upstream_lua)
  else()
    set(suite_runtime luthr_test_host)
  endif()
  add_test(NAME lua_official_${runtime} COMMAND "${CMAKE_COMMAND}"
    "-Druntime=$<TARGET_FILE:${suite_runtime}>" "-Darchive=${suite_archive}"
    "-Dmodule_dir=${suite_modules}" "-Dtarget=${LUTHR_TARGET}"
    "-Drunner=${CMAKE_CROSSCOMPILING_EMULATOR}"
    "-Dtarget_libraries=${CMAKE_SYSROOT}/lib:${CMAKE_SYSROOT}/usr/lib"
    "-Dwork_dir=${CMAKE_CURRENT_BINARY_DIR}/official-${runtime}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/OfficialLua.cmake")
  set_tests_properties(lua_official_${runtime} PROPERTIES LABELS "runtime;compatibility" TIMEOUT 900)
endforeach()

include(LuaApplications.cmake)
foreach(application IN LISTS lua_applications)
  foreach(runtime IN ITEMS upstream luthr)
    set(widths 1)
    set(labels "runtime;compatibility;application;memcheck;smoke")
    if(runtime STREQUAL "luthr")
      list(APPEND widths 4)
      list(APPEND labels parallel)
    endif()
    foreach(width IN LISTS widths)
      set(native 0)
      if(runtime STREQUAL "luthr")
        set(native "${width}")
      endif()
      foreach(collector IN ITEMS incremental generational)
        set(test "lua_app_${application}_${runtime}_${width}_${collector}")
        add_test(NAME "${test}" COMMAND scheduled_${runtime}
          "${CMAKE_CURRENT_SOURCE_DIR}/apps/${application}.lua" "${application}"
          "${collector}" "${width}" "${native}" 8 256 2 1 0
          default-allocator hash-seed=21)
        set_tests_properties("${test}" PROPERTIES LABELS "${labels}" TIMEOUT 60)
      endforeach()
    endforeach()
  endforeach()
endforeach()

set(benchmark_arguments
  "-Dupstream=$<TARGET_FILE:benchmark_upstream>" "-Dluthr=$<TARGET_FILE:benchmark_luthr>"
  "-Dscript=${CMAKE_CURRENT_SOURCE_DIR}/benchmark.lua"
  "-Dmodule_dir=$<TARGET_FILE_DIR:compat_fixture>"
  "-Drunner=${benchmark_runner}"
  "-Dtarget=${LUTHR_TARGET}" "-Dconfig=${CMAKE_BUILD_TYPE}"
  "-Dcompiler=${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")
add_custom_target(benchmark_lua
  COMMAND "${CMAKE_COMMAND}" -E env GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0
    "${CMAKE_COMMAND}" ${benchmark_arguments}
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/lua"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkLua.cmake"
  DEPENDS benchmark_upstream benchmark_luthr compat_fixture
  VERBATIM USES_TERMINAL)

if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING_EMULATOR)
  set(show_arguments --cmake "${CMAKE_COMMAND}" --build-dir "${PROJECT_BINARY_DIR}"
    --target "${LUTHR_TARGET}" --config "${CMAKE_BUILD_TYPE}"
    --luthr "${demo_cli}" --library "$<TARGET_FILE:luthr_shared>"
    --clock "$<TARGET_FILE:compat_fixture>"
    --lua "$<TARGET_FILE:benchmark_luthr>" --upstream "$<TARGET_FILE:benchmark_upstream>"
    --reference-library "$<TARGET_FILE:upstream_lua_reference>")
  set(show_command "${demo_cli}" -E "${PROJECT_SOURCE_DIR}/animated_demo.lua" ${show_arguments})
  add_custom_target(benchmark_show COMMAND ${show_command}
    DEPENDS ${demo_cli_target} benchmark_upstream benchmark_luthr compat_fixture
    VERBATIM USES_TERMINAL)
  add_custom_target(benchmark_show_capture COMMAND ${show_command} --capture-only
    DEPENDS ${demo_cli_target} benchmark_upstream benchmark_luthr compat_fixture
    VERBATIM USES_TERMINAL)
endif()

option(LUTHR_PERFORMANCE_GATE "Check upstream wall time and app scaling with CTest" OFF)
if(LUTHR_PERFORMANCE_GATE)
  add_test(NAME lua_performance_basic COMMAND "${CMAKE_COMMAND}" ${benchmark_arguments}
    -Dperformance_gate=ON -Dbasic=ON -Dsamples=3 -Dwarmups=1
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/performance-basic/lua"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkLua.cmake")
  add_test(NAME lua_app_performance_basic COMMAND "${CMAKE_COMMAND}" ${scheduled_arguments}
    -Dperformance_gate=ON -Dbasic=ON -Dsamples=3 -Dwarmups=1 -Dwork_divisor=8
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/performance-basic/apps"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkScheduled.cmake")
  set_tests_properties(lua_performance_basic lua_app_performance_basic
    PROPERTIES LABELS "performance_basic" RUN_SERIAL TRUE TIMEOUT 180
    ENVIRONMENT "GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0")
  add_test(NAME lua_performance_gate COMMAND "${CMAKE_COMMAND}" ${benchmark_arguments}
    -Dperformance_gate=ON
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/performance-gate/lua"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkLua.cmake")
  add_test(NAME lua_app_performance_gate COMMAND "${CMAKE_COMMAND}" ${scheduled_arguments}
    -Dperformance_gate=ON
    "-Doutput_dir=${PROJECT_BINARY_DIR}/benchmarks/performance-gate/apps"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkScheduled.cmake")
  set_tests_properties(lua_performance_gate lua_app_performance_gate
    PROPERTIES LABELS "performance_gate" RUN_SERIAL TRUE TIMEOUT 900
    ENVIRONMENT "GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0")
  if(CMAKE_CROSSCOMPILING_EMULATOR OR LUTHR_TARGET MATCHES "^armhf-")
    # Guest app runs include a full warmup for each paired process.
    set_tests_properties(lua_app_performance_gate PROPERTIES TIMEOUT 1500)
  endif()
endif()

foreach(case IN ITEMS language native files_modules metatables diagnostics coroutine_close hooks locale
    coroutine_pipeline first_resume)
  foreach(collector IN ITEMS incremental generational)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${case}-${collector}/direct")
    add_test(NAME lua_e2e_${case}_${collector} COMMAND luthr_test_host
      "${CMAKE_CURRENT_SOURCE_DIR}/entry.lua" "$<TARGET_FILE_DIR:compat_fixture>"
      "${CMAKE_CURRENT_SOURCE_DIR}/${case}.lua" "${collector}"
      "${CMAKE_CURRENT_BINARY_DIR}/${case}-${collector}/direct")
    set_tests_properties(lua_e2e_${case}_${collector}
      PROPERTIES LABELS "runtime;compatibility;memcheck;smoke" TIMEOUT 30)
    add_test(NAME lua_compat_${case}_${collector} COMMAND "${CMAKE_COMMAND}"
      "-Dupstream=$<TARGET_FILE:upstream_lua>" "-Dluthr=$<TARGET_FILE:luthr_test_host>"
      "-Dupstream_compiler=$<TARGET_FILE:upstream_luac>"
      "-Dluthr_compiler=$<TARGET_FILE:luthrc>" "-Dcompiler_launch=${LUTHR_COMPILER_LAUNCH}"
      "-Drunner=${CMAKE_CROSSCOMPILING_EMULATOR}"
      "-Dentry=${CMAKE_CURRENT_SOURCE_DIR}/entry.lua"
      "-Dsource=${CMAKE_CURRENT_SOURCE_DIR}/${case}.lua"
      "-Dmodule_dir=$<TARGET_FILE_DIR:compat_fixture>" "-Dcollector=${collector}"
      "-Dwork_dir=${CMAKE_CURRENT_BINARY_DIR}/${case}-${collector}/comparison"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/CompareLua.cmake")
    set_tests_properties(lua_compat_${case}_${collector}
      PROPERTIES LABELS "runtime;compatibility;smoke" TIMEOUT 30)
  endforeach()
endforeach()

if(TARGET debug_worker_stack)
  get_property(e2e_tests DIRECTORY PROPERTY TESTS)
  foreach(test IN LISTS e2e_tests)
    set_tests_properties(${test} PROPERTIES
      ENVIRONMENT "GLIBC_TUNABLES=glibc.pthread.stack_cache_size=0")
  endforeach()
endif()
