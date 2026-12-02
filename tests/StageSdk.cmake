include("${CMAKE_CURRENT_LIST_DIR}/../cmake/StageSdk.cmake")

set(sdk "${build_dir}/sdk")
luthr_owned_build_path("${sdk}" sdk)
file(MAKE_DIRECTORY "${sdk}")
file(WRITE "${sdk}/obsolete-file" "previous SDK")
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
