function(configure_consumer result output)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env
    ${ARGN}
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

  # The host tool may come from an inherited prefix. The module must come
  # from the relocated SDK even when all inherited paths offer a fallback.
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/OwnedPaths.cmake")
  find_package(PkgConfig REQUIRED)
  luthr_owned_build_path("${sdk_dir}/${pkgconfig_dir}/luthr.pc" installed_pc)
  luthr_owned_build_path("${build_dir}/consumer-fallback" fallback)
  luthr_owned_build_path("${fallback}/bin" fallback_bin)
  luthr_owned_build_path("${fallback}/share/pkgconfig/luthr.pc" fallback_pc)
  file(MAKE_DIRECTORY "${fallback_bin}" "${fallback}/share/pkgconfig")
  file(CREATE_LINK "${PKG_CONFIG_EXECUTABLE}" "${fallback_bin}/pkg-config" SYMBOLIC)
  file(RENAME "${installed_pc}" "${fallback_pc}")
  configure_consumer(result output --unset=PKG_CONFIG
    "CMAKE_PREFIX_PATH=${fallback}"
    "CMAKE_FRAMEWORK_PATH=${fallback}"
    "CMAKE_APPBUNDLE_PATH=${fallback}")
  file(RENAME "${fallback_pc}" "${installed_pc}")
  file(REMOVE "${fallback_bin}/pkg-config")
  if(result EQUAL 0 OR NOT output MATCHES "Installed SDK is missing a compatible luthr pkg-config module")
    message(FATAL_ERROR "Installed consumer did not reject the fallback pkg-config package:\n${output}")
  endif()
  load_cache("${build_dir}/consumer" READ_WITH_PREFIX fixture_ PKG_CONFIG_EXECUTABLE)
  if(NOT fixture_PKG_CONFIG_EXECUTABLE STREQUAL "${fallback_bin}/pkg-config")
    message(FATAL_ERROR "Installed consumer did not discover pkg-config through the inherited prefix")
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
