cmake_minimum_required(VERSION 3.25)
if(NOT CMAKE_TOOLCHAIN_FILE)
  message(FATAL_ERROR "Luthr requires CMAKE_TOOLCHAIN_FILE=cmake/toolchains/<toolchain>.cmake. Select it with make configure TARGET=<target>.")
endif()
set(LUTHR_CANDIDATE_VERSION "" CACHE STRING "Explicit version for local release rehearsals")
include(cmake/Version.cmake)
luthr_version("${CMAKE_CURRENT_SOURCE_DIR}" luthr_version)
project(luthr VERSION "${luthr_version}" LANGUAGES C ASM)
set(LUTHR_COMPATIBLE_SINCE 0.0.1)

if((LUTHR_BOOTLIN_READY OR LUTHR_NATIVE_LINUX_READY) AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(luthr_os_define LUA_USE_LINUX)
  set(luthr_loader_origin "$ORIGIN")
  set(luthr_export_option --version-script=)
  set(luthr_pc_private "-lm -ldl -pthread")
  set(luthr_system_libs m ${CMAKE_DL_LIBS})
elseif(LUTHR_DARWIN_READY AND CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  set(luthr_os_define LUA_USE_POSIX LUA_USE_DLOPEN)
  set(luthr_libedit "/usr/lib/libedit.3.dylib")
  set(luthr_cli_define LUA_USE_LIBEDIT LUA_READLINELIB="${luthr_libedit}")
  set(luthr_loader_origin "@loader_path")
  set(luthr_export_option -exported_symbols_list,)
  set(luthr_export_format --darwin-exports)
  set(luthr_pc_private "")
else()
  message(FATAL_ERROR "Configure with the Luthr toolchain for the selected target")
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_INSTALL_LIBDIR lib CACHE STRING "Library directory")
include(GNUInstallDirs)
include(cmake/StageSdk.cmake)
foreach(kind IN LISTS luthr_sdk_dirs)
  luthr_check_sdk_destination("${kind}" "${CMAKE_INSTALL_${kind}}")
endforeach()
include(CMakePackageConfigHelpers)
set(MEMORYCHECK_COMMAND_OPTIONS "--error-exitcode=1 --leak-check=full --errors-for-leak-kinds=definite,indirect --show-leak-kinds=definite,indirect --fair-sched=yes")
find_package(Threads REQUIRED)
if(LUTHR_ARCH STREQUAL "x86_64")
  find_path(VALGRIND_CLIENT_INCLUDE_DIR valgrind.h PATH_SUFFIXES valgrind
    NO_CMAKE_FIND_ROOT_PATH REQUIRED)
  foreach(header IN ITEMS valgrind.h memcheck.h)
    configure_file("${VALGRIND_CLIENT_INCLUDE_DIR}/${header}"
      "${CMAKE_CURRENT_BINARY_DIR}/valgrind-client/${header}" COPYONLY)
  endforeach()
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    set(luthr_tls_option -mtls-dialect=gnu2)
  endif()
  set(luthr_context x86_64)
  set(luthr_codegen ljit_x86_64)
elseif(LUTHR_ARCH STREQUAL "aarch64")
  set(luthr_context arm64)
  set(luthr_codegen ljit_aarch64)
  if(APPLE)
    list(APPEND luthr_codegen ljit_darwin)
  endif()
else()
  set(luthr_context armhf)
  set(luthr_codegen ljit_armhf)
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
include(CTest)
if(LUTHR_NATIVE_LINUX_READY AND BUILD_TESTING)
  message(FATAL_ERROR "Linux tests require a pinned Bootlin collection.")
endif()
include(cmake/LocalRuntime.cmake)
option(LUTHR_THREAD_SANITIZER "Instrument GNU runtime and tests for race checking" OFF)
if(LUTHR_THREAD_SANITIZER)
  if(NOT LUTHR_TARGET STREQUAL "x86_64-linux-gnu" OR
      NOT CMAKE_C_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "ThreadSanitizer requires the pinned x86_64-linux-gnu compiler")
  endif()
  execute_process(COMMAND "${CMAKE_C_COMPILER}" -print-file-name=libtsan.so
    RESULT_VARIABLE sanitizer_result OUTPUT_VARIABLE sanitizer_library
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT sanitizer_result EQUAL 0 OR NOT EXISTS "${sanitizer_library}")
    message(FATAL_ERROR "The pinned compiler's ThreadSanitizer runtime is unavailable")
  endif()
  get_filename_component(sanitizer_runtime_dir "${sanitizer_library}" DIRECTORY)
  add_compile_options("$<$<COMPILE_LANGUAGE:C>:-fsanitize=thread;-fno-omit-frame-pointer>")
  add_link_options(-fsanitize=thread "LINKER:-rpath,${sanitizer_runtime_dir}")
endif()
add_compile_options(
  "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=."
  "-ffile-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=build")
if(LUTHR_TOOLCHAIN_ROOT)
  add_compile_options("-ffile-prefix-map=${LUTHR_TOOLCHAIN_ROOT}=toolchain")
endif()
if(CMAKE_SYSROOT)
  add_compile_options("-ffile-prefix-map=${CMAKE_SYSROOT}=")
elseif(CMAKE_OSX_SYSROOT)
  add_compile_options("-ffile-prefix-map=${CMAKE_OSX_SYSROOT}=")
endif()

function(luthr_c89 target)
  target_compile_options(${target} PRIVATE
    -std=c89 -Wall -Wextra -Wpedantic -pedantic-errors -Werror)
endfunction()

set(generated_include "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
set(facade_header "${generated_include}/luthr/lua.h")
set(facade_source "${CMAKE_CURRENT_BINARY_DIR}/generated/lua_facade.c")
set(export_map "${CMAKE_CURRENT_BINARY_DIR}/generated/exports.map")
add_custom_command(OUTPUT "${facade_header}" "${facade_source}" "${export_map}"
  COMMAND "${CMAKE_COMMAND}" -E env PYTHONDONTWRITEBYTECODE=1
    "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_lua_c89_facade.py"
    --include-dir "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime"
    --header "${facade_header}" --source "${facade_source}"
    --runtime-header "${CMAKE_CURRENT_SOURCE_DIR}/include/luthr/lua_runtime.h"
    --task-header "${CMAKE_CURRENT_SOURCE_DIR}/include/luthr/tasks.h"
    --exports "${export_map}" ${luthr_export_format}
  DEPENDS tools/generate_lua_c89_facade.py tools/generated_output_paths.py
    src/runtime/lua.h src/runtime/luaconf.h src/runtime/lauxlib.h src/runtime/lualib.h
    include/luthr/lua_runtime.h include/luthr/tasks.h
  VERBATIM)
add_custom_target(luthr_facade_header DEPENDS "${facade_header}")

# Keep dispatch and native paths together ahead of collector and scheduler policy.
# Link registered callbacks with the scheduler so callback growth leaves
# ordinary interpreter and C API entry points in the earlier group.
set(lua_sources
  laccess lallocator lapi lbarrier lcode lcontext lcoroscope lctype ldebug ldo ldump lexec lfunc lgate lvm lgc lgcobject lgctable llex lmem lmemcache lmempage lobject lopcodes
  ljit ${luthr_codegen} ljit_portable lpacer lparser lpipe lpolicy lprocess lreclaim lschedulergc lsharing lstate lsweep ltable ltableaccess ltablestorage ltask ltm ltrace lcollector lundump ltablelist lstring lworld lzio lauxlib lbaselib lcorolib
  ldblib lluthrlib lmathlib loadlib loslib lstrlib ltablib lutf8lib linit ltracepage lnursery lapinative lcallback lscheduler ltableiter liolib lregistry lsort lhostgc lactivation)
list(TRANSFORM lua_sources PREPEND "src/runtime/")
list(TRANSFORM lua_sources APPEND ".c")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  include(CheckSymbolExists)
  check_symbol_exists(__freadptr "stdio_ext.h" LUTHR_HAVE_FREADPTR)
  check_symbol_exists(__freadptrinc "stdio_ext.h" LUTHR_HAVE_FREADPTRINC)
  if(LUTHR_HAVE_FREADPTR AND LUTHR_HAVE_FREADPTRINC)
    set_source_files_properties(src/runtime/liolib.c PROPERTIES
      COMPILE_DEFINITIONS LUTHR_STDIO_READPTR)
  endif()
endif()
if(LUTHR_TARGET STREQUAL "armhf-linux-gnu")
  # Lua exposes timestamps as 64-bit integers. lprefix.h already selects
  # 64-bit file offsets, which glibc's 64-bit time interface also requires.
  set(luthr_time_define _TIME_BITS=64)
  set_source_files_properties(src/runtime/loslib.c PROPERTIES
    COMPILE_DEFINITIONS "${luthr_time_define}")
endif()
add_library(luthr_lua_objects OBJECT ${lua_sources}
  "src/runtime/lcontext_${luthr_context}.S")
if(LUTHR_ARCH STREQUAL "aarch64" OR LUTHR_ARCH STREQUAL "armhf")
  target_sources(luthr_lua_objects PRIVATE src/runtime/ljit_fields.c)
endif()
if(LUTHR_ARCH STREQUAL "x86_64")
  target_include_directories(luthr_lua_objects PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/valgrind-client")
  target_compile_definitions(luthr_lua_objects PRIVATE LUA_USE_VALGRIND)
endif()
set_target_properties(luthr_lua_objects PROPERTIES
  C_STANDARD 99 C_STANDARD_REQUIRED ON POSITION_INDEPENDENT_CODE ON)
target_compile_options(luthr_lua_objects PRIVATE
  "$<$<COMPILE_LANGUAGE:C>:-Wall;-Wextra;-Werror;${luthr_tls_option}>")
target_compile_definitions(luthr_lua_objects PRIVATE ${luthr_os_define})
target_compile_definitions(luthr_lua_objects PRIVATE
  "$<$<CONFIG:Debug>:LUAI_ASSERT;LUA_USE_APICHECK>")
target_link_libraries(luthr_lua_objects PRIVATE Threads::Threads)

add_library(luthr_facade_objects OBJECT "${facade_source}" src/lua_runtime.c)
add_dependencies(luthr_facade_objects luthr_facade_header)
set_target_properties(luthr_facade_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
luthr_c89(luthr_facade_objects)
target_link_libraries(luthr_facade_objects PRIVATE Threads::Threads)
# Only implementations including native Lua headers need these native types.
target_compile_options(luthr_facade_objects PRIVATE -Wno-long-long)
target_compile_definitions(luthr_facade_objects PRIVATE
  LLONG_MAX=9223372036854775807LL LLONG_MIN=-9223372036854775807LL-1LL
  ULLONG_MAX=18446744073709551615ULL)
target_include_directories(luthr_facade_objects PRIVATE
  include "${generated_include}" src/runtime)

add_library(luthr_task_objects OBJECT src/policy.c src/tasks.c src/cpu_capacity.c)
add_dependencies(luthr_task_objects luthr_facade_header)
set_target_properties(luthr_task_objects PROPERTIES
  C_STANDARD 99 C_STANDARD_REQUIRED ON POSITION_INDEPENDENT_CODE ON)
target_compile_options(luthr_task_objects PRIVATE -Wall -Wextra -Werror ${luthr_tls_option})
target_include_directories(luthr_task_objects PRIVATE include "${generated_include}" src/runtime)
target_link_libraries(luthr_task_objects PRIVATE Threads::Threads)

foreach(linkage IN ITEMS static shared)
  string(TOUPPER "${linkage}" kind)
  add_library(luthr_${linkage} ${kind}
    $<TARGET_OBJECTS:luthr_lua_objects> $<TARGET_OBJECTS:luthr_facade_objects>
    $<TARGET_OBJECTS:luthr_task_objects>)
  add_library(luthr::${linkage} ALIAS luthr_${linkage})
  set_target_properties(luthr_${linkage} PROPERTIES OUTPUT_NAME luthr EXPORT_NAME ${linkage})
  target_include_directories(luthr_${linkage} PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${generated_include}>"
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/runtime>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
  target_link_libraries(luthr_${linkage} PUBLIC ${luthr_system_libs} Threads::Threads)
endforeach()
set_target_properties(luthr_shared PROPERTIES
  VERSION ${PROJECT_VERSION} SOVERSION 0
  BUILD_RPATH "${luthr_loader_origin}" INSTALL_RPATH "${luthr_loader_origin}")
target_link_options(luthr_shared PRIVATE
  "LINKER:${luthr_export_option}${export_map}")
set_property(TARGET luthr_shared APPEND PROPERTY LINK_DEPENDS
  "${export_map}")

add_executable(luthr src/runtime/lua.c src/lua_tasks.c)
target_compile_definitions(luthr PRIVATE
  ${luthr_os_define} ${luthr_cli_define} LUTHR_VERSION="${PROJECT_VERSION}")
file(RELATIVE_PATH luthr_cli_library_path
  "/${CMAKE_INSTALL_BINDIR}" "/${CMAKE_INSTALL_LIBDIR}")
set_target_properties(luthr PROPERTIES
  C_STANDARD 99 INSTALL_RPATH "${luthr_loader_origin}/${luthr_cli_library_path}")
target_link_libraries(luthr PRIVATE luthr_shared)
add_executable(luthrc src/runtime/luac.c)
set_target_properties(luthrc PROPERTIES C_STANDARD 99)
target_link_libraries(luthrc PRIVATE luthr_static)

install(TARGETS luthr_static luthr_shared luthr luthrc
  EXPORT luthrTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES "${facade_header}" include/luthr/lua_runtime.h include/luthr/tasks.h
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/luthr)
install(FILES src/runtime/lua.h src/runtime/luaconf.h src/runtime/lauxlib.h
  src/runtime/lualib.h src/runtime/lua.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES
  docs/README.md docs/building.md docs/cli.md
  docs/embedding-benchmark.md docs/embedding-example.md docs/embedding-policy.md
  docs/lua-source.md docs/native-worker-expansion.md docs/parallel-state-design.md
  docs/release-verification.md docs/review-exceptions.md docs/runtime-contract.md
  DESTINATION ${CMAKE_INSTALL_DATADIR}/luthr/docs)
install(FILES
  docs/lua/OSIApproved.png docs/lua/README docs/lua/contents.html docs/lua/index.css
  docs/lua/logo.png docs/lua/lua.1 docs/lua/lua.css docs/lua/luac.1
  docs/lua/manual.css docs/lua/manual.html docs/lua/readme.html
  DESTINATION ${CMAKE_INSTALL_DATADIR}/luthr/docs/lua)
install(FILES README.md LICENSE NOTICES DESTINATION ${CMAKE_INSTALL_DATADIR}/luthr)
install(FILES logos/luthr-logo-white-on-black.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/luthr/logos)
set(luthr_config_dir "${CMAKE_INSTALL_LIBDIR}/cmake/luthr")
configure_package_config_file(cmake/luthrConfig.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/luthrConfig.cmake"
  INSTALL_DESTINATION "${luthr_config_dir}")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/luthrVersionCheck.cmake"
  VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
file(READ "${CMAKE_CURRENT_BINARY_DIR}/luthrVersionCheck.cmake" luthr_version_check)
configure_file(cmake/luthrConfigVersion.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/luthrConfigVersion.cmake" @ONLY)
install(EXPORT luthrTargets NAMESPACE luthr:: DESTINATION "${luthr_config_dir}")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/luthrConfig.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/luthrConfigVersion.cmake"
  DESTINATION "${luthr_config_dir}")
set(luthr_pkgconfig_dir "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
file(RELATIVE_PATH luthr_pkgconfig_prefix "/${luthr_pkgconfig_dir}" "/")
configure_file(cmake/luthr.pc.in "${CMAKE_CURRENT_BINARY_DIR}/luthr.pc" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/luthr.pc" DESTINATION "${luthr_pkgconfig_dir}")

if(NOT LUTHR_NATIVE_LINUX_READY)
  configure_file(cmake/PackageSdk.cmake.in "${PROJECT_BINARY_DIR}/PackageSdk.cmake" @ONLY)
  add_custom_target(package_sdk
    COMMAND "${CMAKE_COMMAND}" -P "${PROJECT_BINARY_DIR}/PackageSdk.cmake"
    DEPENDS luthr luthrc luthr_static luthr_shared
    USES_TERMINAL VERBATIM)
endif()

if(LUTHR_ARCH MATCHES "^(aarch64|armhf)$" AND
   (BUILD_TESTING OR LUTHR_NATIVE_LINUX_READY))
  # Native Linux diagnostics use the runner compiler without the cross SDK.
  add_executable(arm_jit_test EXCLUDE_FROM_ALL tests/arm_jit_test.c)
  target_compile_options(arm_jit_test PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(arm_jit_test PRIVATE luthr_static)
  if(NOT APPLE)
    target_link_options(arm_jit_test PRIVATE -Wl,--wrap=mprotect)
  endif()
  if(BUILD_TESTING)
    set_property(TARGET arm_jit_test PROPERTY EXCLUDE_FROM_ALL FALSE)
    luthr_local_runtime(arm_jit_test)
    add_test(NAME arm_jit COMMAND arm_jit_test)
    set_tests_properties(arm_jit PROPERTIES LABELS "smoke;unit;runtime" TIMEOUT 20)
    if(NOT APPLE)
      add_test(NAME arm_jit_denied COMMAND arm_jit_test --deny)
      set_tests_properties(arm_jit_denied PROPERTIES LABELS "smoke;unit;runtime" TIMEOUT 20)
    endif()
  endif()
endif()

if(BUILD_TESTING)
  add_subdirectory(tests)
  if(TARGET arm_jit_test)
    add_dependencies(smoke_build arm_jit_test)
    add_dependencies(unit_build arm_jit_test)
  endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  include(cmake/BenchmarkCms.cmake)
endif()
