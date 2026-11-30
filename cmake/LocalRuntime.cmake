# Private execution paths are used only by non-shipped local test programs.
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  function(luthr_local_runtime target)
    set_property(TARGET ${target} APPEND PROPERTY BUILD_RPATH "@loader_path")
  endfunction()
  return()
endif()
if(LUTHR_TARGET MATCHES "-musl$")
  set(loader "ld-musl-${LUTHR_ARCH}.so.1")
elseif(LUTHR_ARCH STREQUAL "aarch64")
  set(loader ld-linux-aarch64.so.1)
elseif(LUTHR_ARCH STREQUAL "armhf")
  set(loader ld-linux-armhf.so.3)
else()
  set(loader ld-linux-x86-64.so.2)
endif()
set(LUTHR_RUNTIME_LOADER "${CMAKE_SYSROOT}/lib/${loader}")
if(NOT EXISTS "${LUTHR_RUNTIME_LOADER}")
  message(FATAL_ERROR "Selected collection loader missing: ${LUTHR_RUNTIME_LOADER}")
endif()
set(LUTHR_LOCAL_LINK_OPTIONS
  "-Wl,--dynamic-linker,${LUTHR_RUNTIME_LOADER}"
  "-Wl,--disable-new-dtags"
  "-Wl,-rpath,${CMAKE_SYSROOT}/lib:${CMAKE_SYSROOT}/usr/lib")
set(LUTHR_COMPILER_LAUNCH "${LUTHR_RUNTIME_LOADER}" --library-path
  "${CMAKE_SYSROOT}/lib:${CMAKE_SYSROOT}/usr/lib")
function(luthr_local_runtime target)
  target_link_options(${target} PRIVATE ${LUTHR_LOCAL_LINK_OPTIONS})
endfunction()
