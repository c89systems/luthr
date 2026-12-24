if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND LUTHR_TARGET MATCHES "-linux-gnu$")
  add_library(debug_worker_stack OBJECT "${CMAKE_CURRENT_LIST_DIR}/debug_worker_stack_init.c")
  target_compile_options(debug_worker_stack PRIVATE
    -std=c89 -Wall -Wextra -Wpedantic -pedantic-errors -Werror)
  target_link_libraries(debug_worker_stack PRIVATE Threads::Threads)
endif()

function(luthr_check_worker_stack target)
  if(TARGET debug_worker_stack OR LUTHR_TARGET MATCHES "-linux-musl$")
    target_compile_definitions(${target} PRIVATE LUTHR_TEST_WORKER_STACK)
  endif()
endfunction()
