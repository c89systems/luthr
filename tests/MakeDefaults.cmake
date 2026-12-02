find_program(make_program NAMES gmake make REQUIRED)

execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=CONFIG --unset=MAKEFLAGS
  --unset=MFLAGS --unset=MAKEOVERRIDES "${make_program}" --no-print-directory --dry-run
  WORKING_DIRECTORY "${source_dir}" OUTPUT_VARIABLE help RESULT_VARIABLE result)
if(NOT result EQUAL 0 OR NOT help MATCHES "make release-matrix"
    OR NOT help MATCHES "make release: " OR help MATCHES "cmake -S|cmake --build")
  message(FATAL_ERROR "Bare make must list the lifecycle commands: ${help}")
endif()

function(check target config path gate)
  if(config STREQUAL "debug")
    set(expected Debug)
  else()
    set(expected Release)
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=CONFIG --unset=PERFORMANCE_GATE --unset=TEST_RUNNER
    --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKEOVERRIDES --unset=BUILD_DIR
    TARGET=x86_64-linux-gnu "${make_program}" --no-print-directory --dry-run
    -f "${source_dir}/Makefile" ${ARGN} "${target}"
    WORKING_DIRECTORY "${source_dir}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
  string(FIND "${output}" "-B \"${source_dir}/${path}\"" directory)
  if(NOT result EQUAL 0 OR directory LESS 0 OR
      NOT output MATCHES "-DCMAKE_BUILD_TYPE=\"?${expected}\"?([ \r\n]|$)" OR
      NOT output MATCHES "-DLUTHR_PERFORMANCE_GATE=\"?${gate}\"?([ \r\n]|$)")
    message(FATAL_ERROR "Wrong ${target} layout (${ARGN}): ${result}: ${output}${error}")
  endif()
  if(target STREQUAL "install")
    string(FIND "${output}" "--prefix \"${source_dir}/build/install/x86_64-linux-gnu/release\"" prefix)
    if(prefix LESS 0)
      message(FATAL_ERROR "Wrong installation prefix: ${output}")
    endif()
  endif()
endfunction()

foreach(target IN ITEMS build unit test)
  check("${target}" debug build/debug OFF)
endforeach()
foreach(target IN ITEMS benchmark benchmark-parallel benchmark-scheduler benchmark-gc)
  check("${target}" release build/release OFF)
  check("${target}" debug build/debug OFF CONFIG=debug)
endforeach()
check(build release build/release OFF CONFIG=release)
check(install release build/release OFF CONFIG=release)
check(package release build/release OFF)
check(package release build/arm64-apple-darwin/release OFF TARGET=arm64-apple-darwin)
check(test release build/release ON CONFIG=release)
check(test release build/x86_64-linux-musl/release ON TARGET=x86_64-linux-musl CONFIG=release)
check(test release build/armhf-linux-gnu/release OFF TARGET=armhf-linux-gnu CONFIG=release)
check(build debug build/debug OFF BUILD_TESTING=OFF)

foreach(target IN ITEMS unit test memcheck racecheck benchmark)
  execute_process(COMMAND "${make_program}" --no-print-directory --dry-run "${target}" BUILD_TESTING=OFF
    WORKING_DIRECTORY "${source_dir}" RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
  if(result EQUAL 0 OR NOT error MATCHES "${target} requires BUILD_TESTING=ON" OR NOT output STREQUAL "")
    message(FATAL_ERROR "${target} must reject disabled testing before configure: ${output}${error}")
  endif()
endforeach()
