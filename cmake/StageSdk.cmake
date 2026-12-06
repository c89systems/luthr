cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/OwnedPaths.cmake")

set(luthr_sdk_dirs BINDIR LIBDIR INCLUDEDIR DATADIR)

function(luthr_check_sdk_destination kind destination)
  string(FIND "${destination}" "\\" backslash)
  if(destination STREQUAL "" OR IS_ABSOLUTE "${destination}" OR
      destination MATCHES "(^|/)[.][.](/|$)|[;$\"\r\n]" OR NOT backslash EQUAL -1)
    message(FATAL_ERROR "CMAKE_INSTALL_${kind} must be a nonempty relative SDK path: ${destination}")
  endif()
endfunction()

function(luthr_stage_sdk build_dir sdk_dir)
  luthr_owned_build_path("${build_dir}" build_dir)
  luthr_owned_build_path("${sdk_dir}" sdk_dir)
  cmake_path(IS_PREFIX sdk_dir "${build_dir}" contains_build)
  luthr_owned_build_path("${build_dir}/cmake_install.cmake" install_script)
  if(contains_build OR NOT EXISTS "${install_script}")
    message(FATAL_ERROR "Cannot stage SDK from ${build_dir} at ${sdk_dir}")
  endif()

  # CMake validates the effective destinations before generating the install rules.
  file(REMOVE_RECURSE "${sdk_dir}")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=DESTDIR
    "${CMAKE_COMMAND}" --install "${build_dir}" --prefix "${sdk_dir}"
    RESULT_VARIABLE result)
  if(NOT result STREQUAL "0")
    file(REMOVE_RECURSE "${sdk_dir}")
    message(FATAL_ERROR "SDK installation failed at ${sdk_dir}: ${result}")
  endif()
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
  luthr_stage_sdk("${build_dir}" "${sdk_dir}")
endif()
