# Native diagnostics and local installs use the host compiler and libc.
set(LUTHR_TARGET "" CACHE STRING "Selected native Linux target")
if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" OR
   NOT LUTHR_TARGET MATCHES "^(x86_64|aarch64|armhf)-linux-(gnu|musl)$")
  message(FATAL_ERROR "Select a native Linux target on a Linux host.")
endif()
set(LUTHR_ARCH "${CMAKE_MATCH_1}")
set(native_abi "${CMAKE_MATCH_2}")
set(native_arch "${LUTHR_ARCH}")
if(LUTHR_ARCH STREQUAL "armhf")
  set(native_arch "arm[^-]*")
  string(APPEND native_abi eabihf)
endif()

if(NOT "$ENV{LUTHR_NATIVE_COMPILER}" STREQUAL "")
  set(LUTHR_NATIVE_COMPILER "$ENV{LUTHR_NATIVE_COMPILER}" CACHE FILEPATH "Native C compiler" FORCE)
else()
  find_program(LUTHR_NATIVE_COMPILER NAMES gcc-15 gcc REQUIRED)
endif()
execute_process(COMMAND "${LUTHR_NATIVE_COMPILER}" -dumpmachine
  OUTPUT_VARIABLE native_triple OUTPUT_STRIP_TRAILING_WHITESPACE
  COMMAND_ERROR_IS_FATAL ANY)
if(NOT native_triple MATCHES "^${native_arch}(-[^-]+)?-linux-${native_abi}$")
  message(FATAL_ERROR "Compiler target ${native_triple} does not match ${LUTHR_TARGET}.")
endif()
set(CMAKE_C_COMPILER "${LUTHR_NATIVE_COMPILER}" CACHE FILEPATH "Native C compiler" FORCE)
set(CMAKE_ASM_COMPILER "${LUTHR_NATIVE_COMPILER}" CACHE FILEPATH "Native assembler driver" FORCE)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES LUTHR_TARGET LUTHR_NATIVE_COMPILER)
set(LUTHR_NATIVE_LINUX_READY ON)
