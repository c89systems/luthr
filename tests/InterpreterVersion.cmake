string(CONCAT banner
  "Luthr ${version} Copyright (C) 2026 C89 Systems AB\n"
  "Lua 5.5.1 Copyright (C) 1994-2026 Lua.org, PUC-Rio\n")

execute_process(COMMAND ${runner} "${interpreter}" -E -v
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT result STREQUAL "0" OR NOT output STREQUAL banner OR NOT error STREQUAL "")
  message(FATAL_ERROR "Unexpected luthr -v output:\n${output}${error}")
endif()

execute_process(COMMAND ${runner} "${interpreter}" -E -i
  INPUT_FILE /dev/null RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
string(FIND "${output}" "${banner}> " prompt)
if(NOT result STREQUAL "0" OR NOT prompt EQUAL 0 OR NOT error STREQUAL "")
  message(FATAL_ERROR "Unexpected luthr REPL banner:\n${output}${error}")
endif()

execute_process(COMMAND ${runner} "${interpreter}" -E -e "print(_VERSION)"
  RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT result STREQUAL "0" OR NOT output STREQUAL "Lua 5.5\n" OR NOT error STREQUAL "")
  message(FATAL_ERROR "Unexpected luthr script output:\n${output}${error}")
endif()
