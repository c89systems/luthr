file(REMOVE_RECURSE "${build_dir}/consumer")
if(NOT DEFINED sdk_dir)
  set(sdk_dir "${build_dir}/relocated-sdk")
  file(REMOVE_RECURSE "${sdk_dir}")
  file(RENAME "${build_dir}/sdk" "${sdk_dir}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E env PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR=
  "PKG_CONFIG_LIBDIR=${sdk_dir}/lib/pkgconfig"
  "${CMAKE_COMMAND}" -S "${source_dir}/tests/consumer" -B "${build_dir}/consumer"
  -G Ninja "-DCMAKE_TOOLCHAIN_FILE=${toolchain}"
  "-DCPKT_LIFECYCLE_SCRIPTS_DIR=${lifecycle_scripts}" "-DLUTHR_TARGET=${target}"
  "-DCMAKE_CROSSCOMPILING_EMULATOR=${runner}"
  "-DCMAKE_BUILD_TYPE=${config}" "-DCMAKE_PREFIX_PATH=${sdk_dir}"
  "-DCMAKE_FIND_ROOT_PATH=${sdk_dir}"
  "-DLUTHR_SOURCE_DIR=${source_dir}" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${build_dir}/consumer"
  --parallel 1 COMMAND_ERROR_IS_FATAL ANY)
if(NOT compile_only)
  execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${build_dir}/consumer"
    --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
    COMMAND_ERROR_IS_FATAL ANY)
endif()
