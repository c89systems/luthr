# Each runtime gets a fresh, owned working copy; the suite creates files.
file(MAKE_DIRECTORY "${work_dir}")
set(suite "${work_dir}/lua-5.5.1-tests")
file(REMOVE_RECURSE "${suite}")
file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${work_dir}")
if(target MATCHES "-apple-darwin$" AND NOT EXISTS "/dev/full")
  # Exercise buffered-write failures in a child with a zero file limit.
  # Keep the limit in the child so the rest of the suite can write normally.
  set(full_fixture [=[
  local f = io.output("/dev/full")
  assert(f:write("abcd"))   -- write to buffer
  assert(not f:flush())     -- cannot write to device
  assert(f:write("abcd"))   -- write to buffer
  assert(not io.flush())    -- cannot write to device
  assert(f:close())
]=])
  file(READ "${suite}/files.lua" source)
  string(REPLACE "${full_fixture}" "" adjusted "${source}")
  if(adjusted STREQUAL source)
    message(FATAL_ERROR "Official /dev/full fixture not found")
  endif()
  string(REPLACE [["/dev/full"]] "arg[1]" flush_probe "${full_fixture}")
  # Darwin can retry the failed buffered write during close.
  string(REPLACE "assert(f:close())" "f:close()\n  assert(io.type(f) == 'closed file')"
    flush_probe "${flush_probe}")
  set(flush_file "${work_dir}/flush-limit")
  execute_process(COMMAND /bin/sh -c [=[trap '' XFSZ && ulimit -f 0 && exec "$@"]=]
    flush-probe "${runtime}" -E -e "${flush_probe}" - "${flush_file}"
    INPUT_FILE /dev/null RESULT_VARIABLE flush_result ERROR_VARIABLE flush_error)
  file(REMOVE "${flush_file}")
  if(NOT flush_result STREQUAL "0")
    message(FATAL_ERROR "Official buffered-write fixture failed (${flush_result}): ${flush_error}")
  endif()
  file(WRITE "${suite}/files.lua" "${adjusted}")
endif()
if(target MATCHES "-apple-darwin$")
  # Carry into the unrepresentable year through the month field. Darwin
  # handles seconds outside the ordinary range via leap-second adjustment.
  file(READ "${suite}/files.lua" source)
  string(REPLACE [[{year=(1 << 31) + 1899, month=12, day=31, hour=23, min=59, sec=60}]]
    [[{year=(1 << 31) + 1899, month=13, day=1, hour=0, min=0, sec=0}]]
    adjusted "${source}")
  if(adjusted STREQUAL source)
    message(FATAL_ERROR "Official calendar overflow fixture not found")
  endif()
  file(WRITE "${suite}/files.lua" "${adjusted}")
endif()
if(target MATCHES "-linux-musl$")
  # The pinned musl accepts these locale names without Portuguese collation,
  # character classes or decimal separators. Pristine Lua fails these same
  # assumptions. Keep all other tests; locale.lua compares actual libc results.
  file(READ "${suite}/strings.lua" source)
  string(REPLACE "if not _port then\n\n  local locales ="
    "if false then -- Portuguese locale data unavailable in pinned musl\n\n  local locales ="
    adjusted "${source}")
  if(adjusted STREQUAL source)
    message(FATAL_ERROR "Official strings locale guard not found")
  endif()
  file(WRITE "${suite}/strings.lua" "${adjusted}")
  file(READ "${suite}/literals.lua" source)
  string(REPLACE "if os.setlocale(\"pt_BR\") or os.setlocale(\"ptb\") then"
    "if false then -- Portuguese locale data unavailable in pinned musl"
    adjusted "${source}")
  if(adjusted STREQUAL source)
    message(FATAL_ERROR "Official literals locale guard not found")
  endif()
  file(WRITE "${suite}/literals.lua" "${adjusted}")
  message(STATUS "Pinned musl: two Portuguese-locale assumption blocks use differential locale E2E coverage")
endif()
if(target MATCHES "-(linux-musl|apple-darwin)$")
  # A shell can tail-exec the inner process. Keep the outer shell present
  # so this case tests translation to an exit code, as the suite expects.
  file(READ "${suite}/files.lua" source)
  string(REPLACE [[{"sh -c 'kill -s HUP $$'", "exit"}]]
    [[{"sh -c 'kill -s HUP $$'; exit $?", "exit"}]]
    adjusted "${source}")
  if(adjusted STREQUAL source)
    message(FATAL_ERROR "Official nested-shell status fixture not found")
  endif()
  string(REPLACE [[assert(not x and y == v[2])]]
    [[assert(not x and y == v[2], v[1] .. ": got " .. tostring(y) .. " " .. tostring(z))]]
    adjusted "${adjusted}")
  file(WRITE "${suite}/files.lua" "${adjusted}")
endif()
file(MAKE_DIRECTORY "${suite}/libs/P1")
foreach(module IN ITEMS lib1 lib11 lib2 lib21 lib2-v2)
  file(COPY "${module_dir}/${module}.so" DESTINATION "${suite}/libs")
endforeach()

set(launcher "${runtime}")
if(runner)
  # Keep the launcher as argv[0] so subprocess tests re-enter the emulator.
  # Pass the target search path inside the guest, including for clean env tests.
  set(launcher "${work_dir}/lua")
  set(command "exec")
  set(arguments ${runner} -E "LD_LIBRARY_PATH=${target_libraries}")
  foreach(argument IN LISTS arguments)
    string(REPLACE "'" "'\"'\"'" quoted "${argument}")
    string(APPEND command " '${quoted}'")
  endforeach()
  string(REPLACE "'" "'\"'\"'" quoted "${runtime}")
  file(WRITE "${launcher}" "#!/bin/sh\n${command} -0 \"$0\" '${quoted}' \"$@\"\n")
  file(CHMOD "${launcher}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
endif()
# The I/O tests require non-seekable stdin, including when CTest uses /dev/null.
execute_process(COMMAND "${CMAKE_COMMAND}" -E true
  COMMAND "${launcher}" -E all.lua WORKING_DIRECTORY "${suite}"
  RESULT_VARIABLE result OUTPUT_FILE "${work_dir}/stdout.log"
  ERROR_FILE "${work_dir}/stderr.log")
if(NOT result EQUAL 0)
  file(READ "${work_dir}/stderr.log" error)
  message(FATAL_ERROR "Official Lua suite failed (${result}): ${runtime}\n${error}\nOutput: ${work_dir}/stdout.log")
endif()
file(STRINGS "${work_dir}/stdout.log" completion REGEX "^final OK !!!$")
if(NOT completion)
  message(FATAL_ERROR "Official Lua suite did not finish: ${work_dir}/stdout.log")
endif()
