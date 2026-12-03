function(configure_consumer result output)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env
    --unset=CMAKE_PREFIX_PATH --unset=CMAKE_FRAMEWORK_PATH --unset=CMAKE_APPBUNDLE_PATH
    PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR= PKG_CONFIG_LIBDIR=
    "${CMAKE_COMMAND}" -S "${source_dir}/tests/consumer" -B "${build_dir}/consumer"
    -G Ninja "-DCMAKE_TOOLCHAIN_FILE=${toolchain}"
    "-DCPKT_LIFECYCLE_SCRIPTS_DIR=${lifecycle_scripts}" "-DLUTHR_TARGET=${target}"
    "-DCMAKE_CROSSCOMPILING_EMULATOR=${runner}"
    "-DCMAKE_BUILD_TYPE=${config}" "-DCMAKE_PREFIX_PATH=${sdk_dir}"
    "-DCMAKE_FIND_ROOT_PATH=${sdk_dir}"
    "-DLUTHR_SOURCE_DIR=${source_dir}"
    RESULT_VARIABLE status OUTPUT_VARIABLE log ERROR_VARIABLE log)
  set(${result} "${status}" PARENT_SCOPE)
  set(${output} "${log}" PARENT_SCOPE)
endfunction()

file(REMOVE_RECURSE "${build_dir}/consumer")
if(NOT DEFINED sdk_dir)
  set(sdk_dir "${build_dir}/relocated-sdk")
  file(REMOVE_RECURSE "${sdk_dir}")
  file(RENAME "${build_dir}/sdk" "${sdk_dir}")

  # With its own .pc file missing, the relocated SDK must fail configuration
  # even when an inherited prefix offers identical pkg-config metadata.
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/OwnedPaths.cmake")
  luthr_owned_build_path("${sdk_dir}/lib/pkgconfig/luthr.pc" installed_pc)
  luthr_owned_build_path("${build_dir}/consumer-fallback" fallback)
  luthr_owned_build_path("${fallback}/lib/pkgconfig/luthr.pc" fallback_pc)
  file(MAKE_DIRECTORY "${fallback}/lib/pkgconfig")
  file(RENAME "${installed_pc}" "${fallback_pc}")
  set(inherited_prefix "$ENV{CMAKE_PREFIX_PATH}")
  set(ENV{CMAKE_PREFIX_PATH} "${fallback}")
  configure_consumer(result output)
  set(ENV{CMAKE_PREFIX_PATH} "${inherited_prefix}")
  file(RENAME "${fallback_pc}" "${installed_pc}")
  if(result EQUAL 0 OR NOT output MATCHES "The following required packages were not found")
    message(FATAL_ERROR "Installed consumer did not reject the fallback pkg-config package:\n${output}")
  endif()
  file(REMOVE_RECURSE "${build_dir}/consumer")
endif()
configure_consumer(result output)
if(NOT result STREQUAL "0")
  message(FATAL_ERROR "Installed consumer configuration failed:\n${output}")
endif()
message(STATUS "${output}")
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${build_dir}/consumer"
  --parallel 1 COMMAND_ERROR_IS_FATAL ANY)
if(NOT compile_only)
  execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${build_dir}/consumer"
    --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
    COMMAND_ERROR_IS_FATAL ANY)
endif()
