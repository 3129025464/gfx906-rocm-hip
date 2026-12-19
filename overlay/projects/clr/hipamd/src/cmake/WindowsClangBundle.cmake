# SPDX-License-Identifier: MIT
# COMGR 3.5 uses ISA IDs as Windows filenames when unbundling. Decode the
# clang archive in memory and let COMGR select code objects by target ID.
include(FetchContent)
function(hip_enable_windows_clang_bundle target)
  set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
  set(BUILD_SHARED_LIBS OFF)
  if(NOT TARGET zlibstatic)
    # TheRock 9a27442c pins these sources for this SDK's LLVMSupport.
    set(ZLIB_BUILD_TESTING OFF)
    set(ZLIB_BUILD_SHARED OFF)
    set(ZLIB_BUILD_STATIC ON)
    set(ZLIB_INSTALL OFF)
    FetchContent_Declare(hip_ccob_zlib
      URL https://rocm-third-party-deps.s3.us-east-2.amazonaws.com/zlib-1.3.2.tar.gz
      URL_HASH SHA256=bb329a0a2cd0274d05519d61c667c062e06990d72e125ee2dfa8de64f0119d16
      EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(hip_ccob_zlib)
  endif()
  if(NOT TARGET libzstd_static)
    set(ZSTD_BUILD_PROGRAMS OFF)
    set(ZSTD_BUILD_TESTS OFF)
    set(ZSTD_BUILD_SHARED OFF)
    set(ZSTD_BUILD_STATIC ON)
    set(ZSTD_BUILD_COMPRESSION OFF)
    set(ZSTD_BUILD_DICTBUILDER OFF)
    set(ZSTD_BUILD_DEPRECATED OFF)
    FetchContent_Declare(hip_ccob_zstd
      URL https://rocm-third-party-deps.s3.us-east-2.amazonaws.com/zstd-1.5.7.tar.gz
      URL_HASH SHA256=eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3
      SOURCE_SUBDIR build/cmake EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(hip_ccob_zstd)
  endif()
  target_sources(${target} PRIVATE hip_ccob.cpp)
  target_compile_definitions(${target} PRIVATE HIP_CCOB_IN_MEMORY=1)
  target_link_libraries(${target} PRIVATE zlibstatic libzstd_static)
endfunction()
