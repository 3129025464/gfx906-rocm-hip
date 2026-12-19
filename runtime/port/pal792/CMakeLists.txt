cmake_minimum_required(VERSION 3.21)

# The CLR consumes the public PAL interface and the Windows host implementation.
get_filename_component(PAL792_SOURCE_DIR
  "${CMAKE_CURRENT_LIST_DIR}/../pal-public" ABSOLUTE)
include("${CMAKE_CURRENT_LIST_DIR}/Pal792WindowsHeaders.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/Pal792ClrInterface.cmake")

function(pal792_prepare_clr_overlay overlay)
  pal792_add_clr_interface("${overlay}/core"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../src/shared/amdgpu-windows-interop/pal/inc/core")
  # PAL 914's mutex header retains the same public class signatures and adds the
  # Windows critical-section/SRWLOCK definitions omitted from the GPUOpen tree.
  configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/windows-util/palMutex.h"
    "${overlay}/util/palMutex.h" COPYONLY)
  # These fields belong to the CLR-facing representation. The legacy device's
  # GetProperties output has a different layout and must be translated by the
  # bridge. Its confirmed LUID offsets are 0xA74 (high) and 0xA78 (low).
  pal792_replace_header_text(
    "${overlay}/core/palDevice.h"
    [=[        } flags;                                  ///< OS-specific property flags.]=]
    [=[        } flags;                                  ///< OS-specific property flags.

#if defined(_WIN32)
        int32  luidHighPart;
        uint32 luidLowPart;
#endif]=])
endfunction()

pal792_add_windows_headers(pal792_clr_headers "${PAL792_SOURCE_DIR}" pal792_prepare_clr_overlay)
add_library(pal INTERFACE)
target_link_libraries(pal INTERFACE pal792_clr_headers)
target_include_directories(pal792_clr_headers BEFORE INTERFACE
  "${CMAKE_CURRENT_LIST_DIR}/../src/shared/amdgpu-windows-interop/pal/shared/metrohash/src")
target_compile_definitions(pal792_clr_headers INTERFACE
  DD_PLATFORM_WINDOWS_UM=1
  DD_ARCH_BITS=64
  PAL_BUILD_NAVI31=1
  PAL_BUILD_NAVI32=1
  PAL_BUILD_NAVI33=1
  PAL_BUILD_PHOENIX1=1)

include("${CMAKE_CURRENT_LIST_DIR}/Pal792HostUtil.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/Pal792Platform.cmake")
