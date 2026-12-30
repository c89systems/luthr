# The serial executor builds only the pinned Lua sources and the serial
# overlay. No Luthr scheduler, parallel runtime objects, or threads library
# can enter its link.
set(LUTHR_SERIAL_NATIVE_PAGES 32 CACHE STRING "Executable pages per standalone Lua state")
if(NOT LUTHR_SERIAL_NATIVE_PAGES MATCHES "^(0|[1-9][0-9]?[0-9]?)$"
    OR LUTHR_SERIAL_NATIVE_PAGES GREATER 256)
  message(FATAL_ERROR "LUTHR_SERIAL_NATIVE_PAGES must be between 0 and 256")
endif()
set(LUTHR_SERIAL_ARENA_KIB 0 CACHE STRING "Optional per-state standalone object arena in KiB")
if(NOT LUTHR_SERIAL_ARENA_KIB MATCHES "^(0|[1-9][0-9]?[0-9]?)$"
    OR LUTHR_SERIAL_ARENA_KIB GREATER 256)
  message(FATAL_ERROR "LUTHR_SERIAL_ARENA_KIB must be between 0 and 256")
endif()
math(EXPR serial_arena_remainder "${LUTHR_SERIAL_ARENA_KIB} % 4")
if(NOT serial_arena_remainder EQUAL 0)
  message(FATAL_ERROR "LUTHR_SERIAL_ARENA_KIB must be a multiple of 4")
endif()
set(LUTHR_SERIAL_HOST_HEAP_KIB 0 CACHE STRING "Optional per-state host-backed slab budget in KiB")
if(NOT LUTHR_SERIAL_HOST_HEAP_KIB MATCHES "^(0|[1-9][0-9]?[0-9]?[0-9]?)$"
    OR LUTHR_SERIAL_HOST_HEAP_KIB GREATER 2048)
  message(FATAL_ERROR "LUTHR_SERIAL_HOST_HEAP_KIB must be between 0 and 2048")
endif()
math(EXPR serial_host_remainder "${LUTHR_SERIAL_HOST_HEAP_KIB} % 4")
if(NOT serial_host_remainder EQUAL 0)
  message(FATAL_ERROR "LUTHR_SERIAL_HOST_HEAP_KIB must be a multiple of 4")
endif()
set(LUTHR_SERIAL_DATE_LAYOUTS 1 CACHE STRING "Per-state standalone date table layout limit")
if(NOT LUTHR_SERIAL_DATE_LAYOUTS MATCHES "^[01]$")
  message(FATAL_ERROR "LUTHR_SERIAL_DATE_LAYOUTS must be 0 or 1")
endif()
set(LUTHR_SERIAL_FIELD_STEPS 24 CACHE STRING "Operations per standalone field loop plan")
if(NOT LUTHR_SERIAL_FIELD_STEPS MATCHES "^(0|[1-9][0-9]?)$"
    OR LUTHR_SERIAL_FIELD_STEPS GREATER 48)
  message(FATAL_ERROR "LUTHR_SERIAL_FIELD_STEPS must be between 0 and 48")
endif()
set(LUTHR_SERIAL_CALLBACK_KIB 4 CACHE STRING "Per-state standalone Lua callback plan budget in KiB")
if(NOT LUTHR_SERIAL_CALLBACK_KIB MATCHES "^(0|[1-9][0-9]?)$"
    OR LUTHR_SERIAL_CALLBACK_KIB GREATER 16)
  message(FATAL_ERROR "LUTHR_SERIAL_CALLBACK_KIB must be between 0 and 16")
endif()
set(serial_sources ${reference_sources})
set(serial_units lapi.c lauxlib.c lbaselib.c lcode.c lcorolib.c ldblib.c ldebug.c ldo.c lfunc.c lgc.c liolib.c llex.c lmathlib.c lmem.c loadlib.c lobject.c loslib.c lparser.c lstate.c lstrlib.c ltable.c lundump.c lvm.c)
set(serial_overlay "${CMAKE_CURRENT_SOURCE_DIR}/lua-5.5.1.patch")
set(serial_generated "${CMAKE_CURRENT_BINARY_DIR}/overlay")
set(serial_originals)
set(serial_patched)
foreach(unit IN LISTS serial_units)
  list(APPEND serial_originals "${reference_dir}/${unit}")
  list(APPEND serial_patched "${serial_generated}/${unit}")
endforeach()
list(REMOVE_ITEM serial_sources ${serial_originals})
add_custom_command(
  OUTPUT ${serial_patched}
  COMMAND "${CMAKE_COMMAND}"
    "-Dreference_dir=${reference_dir}" "-Doutput_dir=${serial_generated}"
    "-Dunits=${serial_units}" "-Doverlay=${serial_overlay}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/ApplyOverlay.cmake"
  DEPENDS ${serial_originals} "${serial_overlay}"
          "${CMAKE_CURRENT_SOURCE_DIR}/ApplyOverlay.cmake"
  VERBATIM)
add_library(luthr_serial_objects OBJECT EXCLUDE_FROM_ALL
  ${serial_sources} ${serial_patched} serial_read.c serial_codegen.c
  serial_intloop.c serial_vectorloop.c serial_fieldloop.c serial_recordloop.c
  serial_callback.c serial_heap.c serial_hostheap.c serial_modloop.c)
# Keep hot dispatch entries aligned as the compiler and loader change size.
set_source_files_properties(
  "${serial_generated}/ldo.c" "${serial_generated}/lvm.c" "${serial_generated}/lmathlib.c"
  serial_callback.c
  PROPERTIES COMPILE_OPTIONS "-falign-functions=64")
set_source_files_properties("${serial_generated}/liolib.c"
  PROPERTIES COMPILE_DEFINITIONS "_GNU_SOURCE")
set_source_files_properties(serial_vectorloop.c
  PROPERTIES COMPILE_OPTIONS "-ffp-contract=off;-frounding-math")
set_source_files_properties(serial_fieldloop.c
  PROPERTIES COMPILE_DEFINITIONS "SERIAL_FIELD_STEPS=${LUTHR_SERIAL_FIELD_STEPS}")
set_source_files_properties(serial_callback.c
  PROPERTIES COMPILE_DEFINITIONS "SERIAL_CALLBACK_KIB=${LUTHR_SERIAL_CALLBACK_KIB}")
set_target_properties(luthr_serial_objects PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
target_compile_options(luthr_serial_objects PRIVATE ${luthr_tls_option})
target_compile_definitions(luthr_serial_objects PRIVATE ${luthr_os_define}
  "$<$<CONFIG:Debug>:LUA_USE_APICHECK>"
  SERIAL_NATIVE_PAGES=${LUTHR_SERIAL_NATIVE_PAGES}
  SERIAL_ARENA_KIB=${LUTHR_SERIAL_ARENA_KIB}
  SERIAL_HOST_HEAP_KIB=${LUTHR_SERIAL_HOST_HEAP_KIB}
  SERIAL_DATE_LAYOUTS=${LUTHR_SERIAL_DATE_LAYOUTS})
target_include_directories(luthr_serial_objects PRIVATE "${reference_dir}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(luthr_serial_objects PUBLIC ${luthr_system_libs})
add_library(luthr_serial SHARED EXCLUDE_FROM_ALL)
target_link_libraries(luthr_serial PRIVATE luthr_serial_objects)

add_executable(luthr_serial_cli EXCLUDE_FROM_ALL "${reference_dir}/lua.c"
  test_tmpname.c
  "${PROJECT_SOURCE_DIR}/tests/e2e/reference_process_status.c")
set_target_properties(luthr_serial_cli PROPERTIES C_STANDARD 99)
target_compile_definitions(luthr_serial_cli PRIVATE ${luthr_os_define})
target_link_libraries(luthr_serial_cli PRIVATE luthr_serial_objects)
target_link_options(luthr_serial_cli PRIVATE "${export_dynamic}"
  "LINKER:--wrap=system" "LINKER:--wrap=mkstemp" "LINKER:--wrap=mkstemp64"
  "LINKER:--wrap=tmpfile" "LINKER:--wrap=tmpfile64")
luthr_local_runtime(luthr_serial_cli)

add_executable(embed_serial EXCLUDE_FROM_ALL "${PROJECT_SOURCE_DIR}/tests/e2e/embed.c")
set_target_properties(embed_serial PROPERTIES C_STANDARD 99)
target_compile_options(embed_serial PRIVATE -Wall -Wextra -Werror)
target_include_directories(embed_serial PRIVATE "${reference_dir}")
target_link_libraries(embed_serial PRIVATE luthr_serial Threads::Threads ${CMAKE_DL_LIBS})
luthr_local_runtime(embed_serial)

add_executable(serial_allocator_test EXCLUDE_FROM_ALL allocator_test.c)
set_target_properties(serial_allocator_test PROPERTIES C_STANDARD 99)
target_compile_options(serial_allocator_test PRIVATE -Wall -Wextra -Werror)
target_include_directories(serial_allocator_test PRIVATE "${reference_dir}")
target_link_libraries(serial_allocator_test PRIVATE luthr_serial)
luthr_local_runtime(serial_allocator_test)

add_executable(serial_native_stack_test EXCLUDE_FROM_ALL native_stack_test.c)
set_target_properties(serial_native_stack_test PROPERTIES C_STANDARD 99)
target_compile_options(serial_native_stack_test PRIVATE -Wall -Wextra -Werror)
target_include_directories(serial_native_stack_test PRIVATE "${reference_dir}")
target_link_libraries(serial_native_stack_test PRIVATE luthr_serial Threads::Threads)
luthr_local_runtime(serial_native_stack_test)

add_custom_target(benchmark_serial_machine
  COMMAND "${CMAKE_COMMAND}" -E env EMBED_SUITE=serial "${Python3_EXECUTABLE}" -I -B
    "${PROJECT_SOURCE_DIR}/tests/e2e/embed.py" "$<TARGET_FILE_DIR:embed_upstream>"
    "$<TARGET_FILE:luthr_serial>" "$<TARGET_FILE:upstream_lua_reference>"
    "${PROJECT_BINARY_DIR}/benchmarks/serial-machine"
    "${CMAKE_BUILD_TYPE}" "${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}"
    "$<TARGET_FILE:embed_serial>"
  DEPENDS embed_upstream embed_serial
  VERBATIM USES_TERMINAL)

add_custom_target(check_serial_machine
  COMMAND "$<TARGET_FILE:serial_allocator_test>"
  COMMAND "$<TARGET_FILE:serial_native_stack_test>"
  COMMAND "$<TARGET_FILE:luthr_serial_cli>" -E "${CMAKE_CURRENT_SOURCE_DIR}/execution_test.lua"
  COMMAND "${CMAKE_COMMAND}"
    "-Druntime=$<TARGET_FILE:luthr_serial_cli>" "-Darchive=${suite_archive}"
    "-Dmodule_dir=${suite_modules}" "-Dtarget=${LUTHR_TARGET}"
    "-Dwork_dir=${CMAKE_CURRENT_BINARY_DIR}/official"
    -P "${PROJECT_SOURCE_DIR}/tests/e2e/OfficialLua.cmake"
  DEPENDS serial_allocator_test serial_native_stack_test luthr_serial_cli
          lua_suite_lib1 lua_suite_lib11 lua_suite_lib2 lua_suite_lib21 lua_suite_lib2-v2
  VERBATIM USES_TERMINAL)
