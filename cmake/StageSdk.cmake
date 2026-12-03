cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/OwnedPaths.cmake")

function(luthr_check_sdk_destinations prefix)
  foreach(kind IN ITEMS BINDIR LIBDIR INCLUDEDIR DATADIR DATAROOTDIR)
    set(destination "${${prefix}CMAKE_INSTALL_${kind}}")
    if(IS_ABSOLUTE "${destination}" OR destination MATCHES "(^|/)[.][.](/|$)")
      message(FATAL_ERROR "CMAKE_INSTALL_${kind} must stay relative to the SDK prefix: ${destination}")
    endif()
  endforeach()
endfunction()

function(luthr_stage_sdk build_dir sdk_dir)
  luthr_owned_build_path("${build_dir}" build_dir)
  luthr_owned_build_path("${sdk_dir}" sdk_dir)
  cmake_path(IS_PREFIX sdk_dir "${build_dir}" contains_build)
  if(contains_build OR NOT EXISTS "${build_dir}/cmake_install.cmake" OR
      NOT EXISTS "${build_dir}/CMakeCache.txt")
    message(FATAL_ERROR "Cannot stage SDK from ${build_dir} at ${sdk_dir}")
  endif()
  load_cache("${build_dir}" READ_WITH_PREFIX sdk_
    CMAKE_INSTALL_BINDIR CMAKE_INSTALL_LIBDIR CMAKE_INSTALL_INCLUDEDIR
    CMAKE_INSTALL_DATADIR CMAKE_INSTALL_DATAROOTDIR)
  luthr_check_sdk_destinations(sdk_)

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
