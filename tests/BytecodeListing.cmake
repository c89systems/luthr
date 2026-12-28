# Cross the ten-bit constructor limit with nonzero low bits.
string(REPEAT "1," 1101 elements)
set(source "${work_dir}/listing.lua")
file(WRITE "${source}" "local t={${elements}}\n"
  "function t:method(value)\n"
  "  assert(value=='checked' and #self==1101)\n"
  "  for i=1,1101 do assert(self[i]==1) end\n"
  "end\nreturn t:method(...)\n")
execute_process(COMMAND ${runner} ${launch} "${compiler}" -l
  -o "${work_dir}/listing.luac" "${source}"
  RESULT_VARIABLE result OUTPUT_VARIABLE listing ERROR_VARIABLE error)
if(NOT result STREQUAL "0")
  message(FATAL_ERROR "luthrc -l failed (${result})\n${error}")
endif()

function(check_annotation opcode expected)
  string(REGEX MATCH "${opcode}[^\n]*" line "${listing}")
  if(NOT line MATCHES "; ${expected}$")
    message(FATAL_ERROR "Expected ${opcode} annotation '${expected}', got '${line}'")
  endif()
endfunction()
check_annotation(NEWTABLE 1101)
check_annotation(SELF "\"method\"")
check_annotation(TAILCALL "all in")

# The offset printed for the last batch plus its size must cover the table.
string(REPLACE ";" "#" listing "${listing}")
string(REGEX MATCHALL "SETLIST[^\n]*" batches "${listing}")
list(GET batches -1 last)
if(NOT last MATCHES "SETLIST[ \t]+[0-9]+ ([0-9]+) [0-9]+k[ \t]+# ([0-9]+)$")
  message(FATAL_ERROR "Expected extended SETLIST, got '${last}'")
endif()
math(EXPR total "${CMAKE_MATCH_1} + ${CMAKE_MATCH_2}")
if(NOT total EQUAL 1101)
  message(FATAL_ERROR "Final SETLIST ends at ${total}, expected 1101")
endif()
