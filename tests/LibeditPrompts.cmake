include("${CMAKE_CURRENT_LIST_DIR}/../cmake/OwnedPaths.cmake")
luthr_owned_build_path("${build_dir}/libedit-prompts.lua" input)
file(WRITE "${input}" "return (\n6 * 7)\n")
cmake_path(GET libedit PARENT_PATH libedit_dir)
cmake_path(GET libedit FILENAME libedit_name)

function(check_prompts library expected_error)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=LUA_INIT --unset=LUA_INIT_5_5
    "DYLD_LIBRARY_PATH=${libedit_dir}" "LUA_READLINELIB=${library}"
    "${interpreter}" -W -i INPUT_FILE "${input}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(NOT result STREQUAL "0" OR NOT error STREQUAL expected_error OR
      NOT output MATCHES "\n> >> 42\n> \n$")
    message(FATAL_ERROR "Unexpected redirected REPL output with ${library}:\n${output}${error}")
  endif()
endfunction()

# The missing library must produce a warning even though stdio also shows prompts.
luthr_owned_build_path("${build_dir}/missing-libedit-for-prompt-test.dylib" missing_libedit)
if(EXISTS "${missing_libedit}")
  message(FATAL_ERROR "Expected a nonexistent library at ${missing_libedit}")
endif()
check_prompts("${missing_libedit}" "Lua warning: unable to load readline library '${missing_libedit}'\n")

# The loader resolves the leaf name to the same image as the full path.
check_prompts("${libedit}" "")
check_prompts("${libedit_name}" "")
