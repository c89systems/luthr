file(REMOVE_RECURSE "${build_dir}/sdk")
execute_process(COMMAND "${CMAKE_COMMAND}" --install "${build_dir}"
  --prefix "${build_dir}/sdk" RESULT_VARIABLE result)
if(NOT result EQUAL 0)
  message(FATAL_ERROR "SDK installation failed: ${result}")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/CheckSdkDocs.cmake")
luthr_check_sdk_docs("${build_dir}/sdk")
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files
  "${CMAKE_CURRENT_LIST_DIR}/../NOTICES" "${build_dir}/sdk/share/luthr/NOTICES"
  COMMAND_ERROR_IS_FATAL ANY)
