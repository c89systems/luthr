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
  luthr_owned_build_path("${build_dir}/luthr-sdk-destinations" plan)
  if(contains_build OR NOT EXISTS "${build_dir}/cmake_install.cmake" OR
      NOT EXISTS "${plan}")
    message(FATAL_ERROR "Cannot stage SDK from ${build_dir} at ${sdk_dir}")
  endif()
  file(STRINGS "${plan}" destinations)
  list(LENGTH destinations count)
  list(LENGTH luthr_sdk_dirs expected)
  if(NOT count EQUAL expected)
    message(FATAL_ERROR "Incomplete SDK install destinations: ${plan}")
  endif()
  foreach(kind IN LISTS luthr_sdk_dirs)
    list(POP_FRONT destinations entry)
    if(NOT entry MATCHES "^${kind}=(.*)$")
      message(FATAL_ERROR "Invalid SDK install destination in ${plan}: ${entry}")
    endif()
    luthr_check_sdk_destination("${kind}" "${CMAKE_MATCH_1}")
  endforeach()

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
