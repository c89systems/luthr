cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/DependencyArchive.cmake")

set(CPKT_DEPENDENCY_CACHE "" CACHE PATH "Shared verified cpkt dependency cache")
luthr_dependency_cache(cache)
set(reference_name lua-5.5.1.tar.gz)
set(reference_digest 1c4b4068d67061f2a2231ad2b5422e77acea1487ea9890f6320af614f4373dce)
set(suite_name lua-5.5.1-tests.tar.gz)
set(suite_digest da07b543872dc0bb2ff12aabd0c248578d78df3eb6b67efdc537a46d455c7f31)

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
  luthr_acquire_archive("${cache}" "${reference_name}" "${reference_digest}"
    "https://www.lua.org/ftp/${reference_name}")
  luthr_acquire_archive("${cache}" "${suite_name}" "${suite_digest}"
    "https://www.lua.org/tests/${suite_name}")
else()
  set(reference_archive "${cache}/archives/sha256/${reference_digest}/${reference_name}")
  set(suite_archive "${cache}/archives/sha256/${suite_digest}/${suite_name}")
  luthr_verify_archive("${reference_archive}" "${reference_digest}")
  luthr_verify_archive("${suite_archive}" "${suite_digest}")
endif()
