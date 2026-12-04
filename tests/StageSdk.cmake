include("${CMAKE_CURRENT_LIST_DIR}/../cmake/StageSdk.cmake")

set(sdk "${build_dir}/sdk")
luthr_owned_build_path("${sdk}" sdk)
set(fixture "${build_dir}/stage-sdk-fixture")
luthr_owned_build_path("${fixture}" fixture)
luthr_owned_build_path("${sdk}/obsolete-file" marker)
luthr_owned_build_path("${fixture}/luthr-sdk-destinations" plan)
luthr_owned_build_path("${fixture}/cmake_install.cmake" install_script)
file(MAKE_DIRECTORY "${sdk}")
file(WRITE "${marker}" "previous SDK")
file(MAKE_DIRECTORY "${fixture}")
file(WRITE "${install_script}" "message(FATAL_ERROR \"unexpected install\")\n")
file(WRITE "${plan}" "BINDIR=bin\nLIBDIR=lib\nINCLUDEDIR=include\nDATADIR=share\n")
execute_process(COMMAND "${CMAKE_COMMAND}" "-Dbuild_dir=${fixture}" "-Dsdk_dir=${sdk}"
  -P "${CMAKE_CURRENT_LIST_DIR}/../cmake/StageSdk.cmake"
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
if(result EQUAL 0 OR NOT output MATCHES "Missing SDK install destinations" OR
    NOT EXISTS "${marker}")
  message(FATAL_ERROR "An unrelated destination file authorized staging: ${output}")
endif()

file(WRITE "${install_script}"
  "invalid ${luthr_sdk_destinations_begin}# BINDIR=bin\n# LIBDIR=lib\n# INCLUDEDIR=include\n# DATADIR=share\n${luthr_sdk_destinations_end}\n")
execute_process(COMMAND "${CMAKE_COMMAND}" "-Dbuild_dir=${fixture}" "-Dsdk_dir=${sdk}"
  -P "${CMAKE_CURRENT_LIST_DIR}/../cmake/StageSdk.cmake"
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
if(result EQUAL 0 OR NOT output MATCHES "Invalid SDK install destinations marker" OR
    NOT EXISTS "${marker}")
  message(FATAL_ERROR "A malformed opening marker reached staging: ${output}")
endif()

foreach(destination IN ITEMS "${fixture}/outside" "../outside" ""
    "$<1:${fixture}/outside>" "sha\rre" "share\r")
  file(WRITE "${install_script}"
    "${luthr_sdk_destinations_begin}# BINDIR=bin\n# LIBDIR=lib\n# INCLUDEDIR=include\n# DATADIR=${destination}\n${luthr_sdk_destinations_end}\n"
    "message(FATAL_ERROR \"unexpected install\")\n")
  execute_process(COMMAND "${CMAKE_COMMAND}" "-Dbuild_dir=${fixture}" "-Dsdk_dir=${sdk}"
    -P "${CMAKE_CURRENT_LIST_DIR}/../cmake/StageSdk.cmake"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
  if(result EQUAL 0 OR NOT output MATCHES "CMAKE_INSTALL_DATADIR must be a nonempty relative SDK path|Nonliteral SDK install destinations" OR
      NOT EXISTS "${marker}")
    message(FATAL_ERROR "An invalid install directory reached staging: ${output}")
  endif()
endforeach()

# A redirected fixture must be rejected before the first fixture write.
luthr_owned_build_path("${fixture}/redirect-check" redirect_check)
file(MAKE_DIRECTORY "${redirect_check}")
set(link "${redirect_check}/stage-sdk-fixture")
if(IS_SYMLINK "${link}")
  file(REMOVE "${link}")
endif()
file(CREATE_LINK "${fixture}" "${link}" SYMBOLIC)
execute_process(COMMAND "${CMAKE_COMMAND}" "-Dbuild_dir=${redirect_check}"
  -P "${CMAKE_CURRENT_LIST_FILE}" RESULT_VARIABLE result ERROR_VARIABLE output)
file(REMOVE "${link}")
if(result EQUAL 0 OR NOT output MATCHES "Expected an owned path below" OR
    EXISTS "${redirect_check}/sdk/obsolete-file")
  message(FATAL_ERROR "A redirected fixture reached staging: ${output}")
endif()

set(ENV{DESTDIR} "${build_dir}/unexpected-destdir")
luthr_stage_sdk("${build_dir}" "${sdk}")
if(EXISTS "${marker}" OR EXISTS "$ENV{DESTDIR}")
  message(FATAL_ERROR "SDK staging left obsolete files or honored DESTDIR")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/CheckSdkDocs.cmake")
luthr_check_sdk_docs("${sdk}/${doc_dir}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files
  "${CMAKE_CURRENT_LIST_DIR}/../NOTICES" "${sdk}/${doc_dir}/NOTICES"
  COMMAND_ERROR_IS_FATAL ANY)
