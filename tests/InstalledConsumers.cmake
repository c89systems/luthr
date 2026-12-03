function(configure_consumer consumer_build result output)
  set(pkg_config_cache "")
  if(DEFINED fixture_pkg_config_args)
    # Keep the entire argument list in one -D option.
    string(REPLACE ";" "\\;" pkg_config_cache "-DPKG_CONFIG_ARGN:STRING=${fixture_pkg_config_args}")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env
    ${ARGN}
    PKG_CONFIG_PATH= PKG_CONFIG_SYSROOT_DIR= PKG_CONFIG_LIBDIR=
    "${CMAKE_COMMAND}" -S "${source_dir}/tests/consumer" -B "${consumer_build}"
    -G Ninja "-DCMAKE_TOOLCHAIN_FILE=${toolchain}"
    "-DCPKT_LIFECYCLE_SCRIPTS_DIR=${lifecycle_scripts}" "-DLUTHR_TARGET=${target}"
    "-DCMAKE_CROSSCOMPILING_EMULATOR=${runner}"
    "-DCMAKE_BUILD_TYPE=${config}" "-DCMAKE_PREFIX_PATH=${sdk_dir}"
    "-DCMAKE_FIND_ROOT_PATH=${sdk_dir}"
    "-DLUTHR_SOURCE_DIR=${source_dir}"
    ${pkg_config_cache}
    RESULT_VARIABLE status OUTPUT_VARIABLE log ERROR_VARIABLE log)
  set(${result} "${status}" PARENT_SCOPE)
  set(${output} "${log}" PARENT_SCOPE)
endfunction()

set(consumer "${build_dir}/consumer")
file(REMOVE_RECURSE "${consumer}")
if(NOT DEFINED sdk_dir)
  set(sdk_dir "${build_dir}/relocated-sdk")
  file(REMOVE_RECURSE "${sdk_dir}")
  file(RENAME "${build_dir}/sdk" "${sdk_dir}")
  set(check_fallback TRUE)
endif()

configure_consumer("${consumer}" result output)
if(NOT result STREQUAL "0")
  message(FATAL_ERROR "Installed consumer configuration failed:\n${output}")
endif()
message(STATUS "${output}")

if(check_fallback)
  # The host tool may come from an inherited prefix. The module must come
  # from the relocated SDK even when all inherited paths offer a fallback.
  include("${CMAKE_CURRENT_LIST_DIR}/../cmake/OwnedPaths.cmake")
  load_cache("${consumer}" READ_WITH_PREFIX host_ PKG_CONFIG_EXECUTABLE PKG_CONFIG_ARGN)
  luthr_owned_build_path("${sdk_dir}/${pkgconfig_dir}/luthr.pc" installed_pc)
  luthr_owned_build_path("${build_dir}/consumer-fallback" fallback)
  file(REMOVE_RECURSE "${fallback}")
  set(fallback_tool "${fallback}/bin/pkg-config")
  set(fallback_pc "${fallback}/share/pkgconfig/luthr.pc")
  set(competing_root "${fallback}/package-root")
  set(fallback_build "${fallback}/build")
  file(MAKE_DIRECTORY "${fallback}/bin" "${fallback}/share/pkgconfig" "${competing_root}/bin")
  # Require two probe arguments and pass the original host arguments through.
  set(fixture_pkg_config_args "--luthr-fixture;argument with spaces\; and a semicolon;${host_PKG_CONFIG_ARGN}")
  file(WRITE "${fallback_tool}" [=[#!/bin/sh
if [ "$1" != "--luthr-fixture" ] || [ "$2" != "argument with spaces; and a semicolon" ]; then
  printf '%s\n' 'The pkg-config fixture arguments were lost or split' >&2
  exit 1
fi
shift 2
exec "$LUTHR_TEST_PKG_CONFIG" "$@"
]=])
  file(CHMOD "${fallback_tool}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
  file(CREATE_LINK "${fallback_tool}" "${competing_root}/bin/pkg-config" SYMBOLIC)
  file(RENAME "${installed_pc}" "${fallback_pc}")
  # A package root takes precedence over CMAKE_PREFIX_PATH in tool discovery.
  set(caller_root "$ENV{PkgConfig_ROOT}")
  set(ENV{PkgConfig_ROOT} "${competing_root}")
  configure_consumer("${fallback_build}" result output
    --unset=PKG_CONFIG --unset=PkgConfig_ROOT --unset=PKGCONFIG_ROOT
    "LUTHR_TEST_PKG_CONFIG=${host_PKG_CONFIG_EXECUTABLE}"
    "CMAKE_PREFIX_PATH=${fallback}"
    "CMAKE_FRAMEWORK_PATH=${fallback}"
    "CMAKE_APPBUNDLE_PATH=${fallback}")
  set(ENV{PkgConfig_ROOT} "${caller_root}")
  file(RENAME "${fallback_pc}" "${installed_pc}")
  if(result EQUAL 0 OR NOT output MATCHES "Installed SDK is missing a compatible luthr pkg-config module")
    message(FATAL_ERROR "Installed consumer did not reject the fallback pkg-config package:\n${output}")
  endif()
  load_cache("${fallback_build}" READ_WITH_PREFIX fixture_ PKG_CONFIG_EXECUTABLE)
  if(NOT fixture_PKG_CONFIG_EXECUTABLE STREQUAL fallback_tool)
    message(FATAL_ERROR "Installed consumer did not discover pkg-config through the inherited prefix")
  endif()
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${consumer}"
  --parallel 1 COMMAND_ERROR_IS_FATAL ANY)
if(NOT compile_only)
  execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${consumer}"
    --parallel 1 --stop-on-failure --output-on-failure --no-tests=error
    COMMAND_ERROR_IS_FATAL ANY)
endif()
