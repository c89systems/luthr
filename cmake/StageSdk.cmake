cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/OwnedPaths.cmake")

function(luthr_stage_sdk build_dir sdk_dir)
  luthr_owned_build_path("${build_dir}" build_dir)
  luthr_owned_build_path("${sdk_dir}" sdk_dir)
  cmake_path(IS_PREFIX sdk_dir "${build_dir}" contains_build)
  if(contains_build OR NOT EXISTS "${build_dir}/cmake_install.cmake")
    message(FATAL_ERROR "Cannot stage SDK from ${build_dir} at ${sdk_dir}")
  endif()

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
