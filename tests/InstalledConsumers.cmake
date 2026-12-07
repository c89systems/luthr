set(consumer "${build_dir}/consumer")
file(REMOVE_RECURSE "${consumer}")
if(NOT DEFINED sdk_dir)
  set(sdk_dir "${build_dir}/relocated-sdk")
  file(REMOVE_RECURSE "${sdk_dir}")
  file(RENAME "${build_dir}/sdk" "${sdk_dir}")
  include("${source_dir}/cmake/CheckSdkDocs.cmake")
  luthr_check_sdk_docs("${sdk_dir}/${doc_dir}")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files
    "${source_dir}/NOTICES" "${sdk_dir}/${doc_dir}/NOTICES" COMMAND_ERROR_IS_FATAL ANY)
endif()

execute_process(COMMAND "${CMAKE_COMMAND}" -E env
  PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR= PKG_CONFIG_LIBDIR=
  "${CMAKE_COMMAND}" -S "${source_dir}/tests/consumer" -B "${consumer}"
  -G Ninja "-DCMAKE_TOOLCHAIN_FILE=${toolchain}"
  "-DCPKT_LIFECYCLE_SCRIPTS_DIR=${lifecycle_scripts}" "-DLUTHR_TARGET=${target}"
  "-DCMAKE_CROSSCOMPILING_EMULATOR=${runner}"
  "-DCMAKE_BUILD_TYPE=${config}" "-DCMAKE_PREFIX_PATH=${sdk_dir}"
  "-DCMAKE_FIND_ROOT_PATH=${sdk_dir}"
  "-Dluthr_DIR=${sdk_dir}/${config_dir}"
  "-DLUTHR_PKGCONFIG_DIR=${sdk_dir}/${pkgconfig_dir}"
  "-DLUTHR_SOURCE_DIR=${source_dir}"
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
if(NOT result STREQUAL "0")
  message(FATAL_ERROR "Installed consumer configuration failed:\n${output}")
endif()
message(STATUS "${output}")

execute_process(COMMAND "${CMAKE_COMMAND}" --build "${consumer}"
  --parallel 1 COMMAND_ERROR_IS_FATAL ANY)
if(NOT compile_only)
  execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${consumer}"
    --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
    COMMAND_ERROR_IS_FATAL ANY)
endif()
