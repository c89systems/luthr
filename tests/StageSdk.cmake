include("${CMAKE_CURRENT_LIST_DIR}/../cmake/StageSdk.cmake")

set(sdk "${build_dir}/sdk")
luthr_owned_build_path("${sdk}" sdk)
file(MAKE_DIRECTORY "${sdk}")
file(WRITE "${sdk}/obsolete-file" "previous SDK")
set(fixture "${build_dir}/stage-sdk-fixture")
file(MAKE_DIRECTORY "${fixture}")
foreach(destination IN ITEMS "${fixture}/outside" "../outside")
  file(WRITE "${fixture}/CMakeCache.txt" "CMAKE_INSTALL_LIBDIR:PATH=${destination}\n")
  file(WRITE "${fixture}/cmake_install.cmake" "message(FATAL_ERROR \"unexpected install\")\n")
  execute_process(COMMAND "${CMAKE_COMMAND}" "-Dbuild_dir=${fixture}" "-Dsdk_dir=${sdk}"
    -P "${CMAKE_CURRENT_LIST_DIR}/../cmake/StageSdk.cmake"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
  if(result EQUAL 0 OR NOT output MATCHES "CMAKE_INSTALL_LIBDIR must stay relative" OR
      NOT EXISTS "${sdk}/obsolete-file")
    message(FATAL_ERROR "An invalid install directory reached staging: ${output}")
  endif()
endforeach()
set(ENV{DESTDIR} "${build_dir}/unexpected-destdir")
luthr_stage_sdk("${build_dir}" "${sdk}")
if(EXISTS "${sdk}/obsolete-file" OR EXISTS "$ENV{DESTDIR}")
  message(FATAL_ERROR "SDK staging left obsolete files or honored DESTDIR")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/CheckSdkDocs.cmake")
luthr_check_sdk_docs("${sdk}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files
  "${CMAKE_CURRENT_LIST_DIR}/../NOTICES" "${sdk}/share/luthr/NOTICES"
  COMMAND_ERROR_IS_FATAL ANY)
