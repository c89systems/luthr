find_program(serial_patch NAMES patch REQUIRED)
file(MAKE_DIRECTORY "${output_dir}")
foreach(unit IN LISTS units)
  file(COPY_FILE "${reference_dir}/${unit}" "${output_dir}/${unit}")
endforeach()
execute_process(
  COMMAND "${serial_patch}" --batch --forward --fuzz=0 -p1 -i "${overlay}"
  WORKING_DIRECTORY "${output_dir}"
  COMMAND_ERROR_IS_FATAL ANY)
