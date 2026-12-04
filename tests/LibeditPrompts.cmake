include("${CMAKE_CURRENT_LIST_DIR}/../cmake/OwnedPaths.cmake")
luthr_owned_build_path("${build_dir}/libedit-prompts.lua" input)
file(WRITE "${input}" "return (\n6 * 7)\n")
cmake_path(GET libedit PARENT_PATH libedit_dir)
cmake_path(GET libedit FILENAME libedit_name)

# The loader resolves the leaf name to the same image as the full path.
foreach(library IN ITEMS "${libedit}" "${libedit_name}")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=LUA_INIT --unset=LUA_INIT_5_5
    "DYLD_LIBRARY_PATH=${libedit_dir}" "LUA_READLINELIB=${library}"
    "${interpreter}" -W -i INPUT_FILE "${input}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
  # Warnings distinguish a failed load from libedit, even if stdio shows prompts.
  if(NOT result STREQUAL "0" OR NOT error STREQUAL "" OR NOT output MATCHES "\n> >> 42\n> \n$")
    message(FATAL_ERROR "Unexpected redirected REPL output with ${library}:\n${output}${error}")
  endif()
endforeach()
