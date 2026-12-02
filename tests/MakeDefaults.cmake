find_program(make_program NAMES gmake make REQUIRED)

function(check target config path)
  if(config STREQUAL "debug")
    set(expected Debug)
  else()
    set(expected Release)
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env --unset=CONFIG
    --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKEOVERRIDES --unset=BUILD_DIR
    TARGET=x86_64-linux-gnu "${make_program}" --no-print-directory --dry-run
    -f "${source_dir}/Makefile" ${ARGN} "${target}"
    WORKING_DIRECTORY "${source_dir}"
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error)
  string(FIND "${output}" "-B \"${source_dir}/${path}\"" directory)
  if(NOT result EQUAL 0 OR directory LESS 0 OR
      NOT output MATCHES "-DCMAKE_BUILD_TYPE=\"?${expected}\"?([ \r\n]|$)")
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
  check("${target}" debug build/debug)
endforeach()
foreach(target IN ITEMS benchmark benchmark-parallel benchmark-scheduler benchmark-gc)
  check("${target}" release build/release)
  check("${target}" debug build/debug CONFIG=debug)
endforeach()
check(build release build/release CONFIG=release)
check(install release build/release CONFIG=release)
check(package release build/release)
check(package release build/arm64-apple-darwin/release TARGET=arm64-apple-darwin)
