function(check_limit environment expected)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env "LUTHR_MAX_THREADS=${environment}"
      ${runner} "${interpreter}" ${ARGN} -e
      "print(require('luthr.tasks').thread_limit())"
    RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE error
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT status EQUAL 0 OR NOT output STREQUAL "${expected}")
    message(FATAL_ERROR "Thread limit '${output}', expected ${expected}. ${error}")
  endif()
endfunction()

check_limit(3 3)
check_limit(invalid 4 --max-threads 4)
check_limit(4 5 --max-threads=5)
check_limit(invalid 10000 -E)

execute_process(
  COMMAND ${runner} "${interpreter}" --max-threads 1 -e "error('ran')"
  RESULT_VARIABLE status ERROR_VARIABLE error)
if(status EQUAL 0 OR NOT error MATCHES "thread limit must be an integer")
  message(FATAL_ERROR "Invalid thread limit was accepted. ${error}")
endif()

execute_process(
  COMMAND ${runner} "${interpreter}" --max-threads 6 -e
    "local tasks = require('luthr.tasks'); assert(tasks.thread_limit(2) == 2);
     local done = coroutine.channel();
     coroutine.spawn(function() done:send(tasks.snapshot()) end);
     local snapshot = done:recv();
     assert(snapshot.slots == 1 and snapshot.workers == 2 and snapshot.worker_limit == 2)"
  RESULT_VARIABLE status ERROR_VARIABLE error)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "Lua startup limit did not size the scheduler. ${error}")
endif()
