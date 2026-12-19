# Enables public GPUOpen PAL 841 client-792 declarations in an MSVC x64 build.
# The handle declarations and CPU helpers follow the public AMD Windows PAL 914
# headers. PlatformCreateInfo, DeviceProperties and the public virtual methods
# remain the declarations supplied by the pinned PAL 841 source tree.
function(pal792_replace_header_text path match replacement)
    file(READ "${path}" contents)
    string(FIND "${contents}" "${match}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "Expected source text missing from ${path}")
    endif()
    string(REPLACE "${match}" "${replacement}" contents "${contents}")
    file(CONFIGURE OUTPUT "${path}" CONTENT "${contents}" @ONLY)
endfunction()

function(pal792_add_windows_headers target public_root)
    if(NOT EXISTS "${public_root}/inc/core/palLib.h")
        message(FATAL_ERROR "PAL 841 source tree is missing at ${public_root}")
    endif()
    # Prepare each ABI variant from pristine headers; consumers see only the final changes.
    set(overlay "${CMAKE_CURRENT_BINARY_DIR}/${target}-work")
    set(published "${CMAKE_CURRENT_BINARY_DIR}/${target}-include")
    file(GLOB_RECURSE headers CONFIGURE_DEPENDS RELATIVE "${public_root}/inc" "${public_root}/inc/*.h")
    foreach(header IN LISTS headers)
        configure_file("${public_root}/inc/${header}" "${overlay}/${header}" COPYONLY)
    endforeach()
    pal792_replace_header_text("${overlay}/core/pal.h"
        [=[#include "palSysUtil.h"]=]
        [=[#include "palSysUtil.h"

#if defined(_WIN32)
struct HMONITOR__;
struct HWND__;
struct _SECURITY_ATTRIBUTES;
#endif]=])
    pal792_replace_header_text("${overlay}/core/pal.h"
        [=[#if   defined(__unix__)

typedef void*   OsDisplayHandle;]=]
        [=[#if defined(_WIN32)
typedef ::HMONITOR__* OsDisplayHandle;
typedef ::HWND__* OsWindowHandle;
typedef void* OsExternalHandle;
typedef uint32 OsVideoSessionHandle;
constexpr OsWindowHandle NullWindowHandle = nullptr;
#elif defined(__unix__)

typedef void*   OsDisplayHandle;]=])
    pal792_replace_header_text("${overlay}/util/palSysUtil.h"
        [=[#if   defined(__unix__)
#define PAL_HAS_CPUID]=]
        [=[#if defined(_WIN32)
#define PAL_HAS_CPUID 1
#include <intrin.h>
#elif defined(__unix__)
#define PAL_HAS_CPUID]=])
    pal792_replace_header_text("${overlay}/util/palSysUtil.h"
        [=[#if   defined(__unix__)
    __get_cpuid]=]
        [=[#if defined(_WIN32)
    __cpuid(reinterpret_cast<int32*>(pRegValues), static_cast<int32>(level));
#elif defined(__unix__)
    __get_cpuid]=])
    pal792_replace_header_text("${overlay}/util/palSysUtil.h"
        [=[#if   defined(__unix__)
    __cpuid_count]=]
        [=[#if defined(_WIN32)
    __cpuidex(reinterpret_cast<int32*>(pRegValues), static_cast<int32>(level), static_cast<int32>(sublevel));
#elif defined(__unix__)
    __cpuid_count]=])
    pal792_replace_header_text("${overlay}/util/palInlineFuncs.h"
        [=[    return strcasecmp(pDst, pSrc);]=]
        [=[#if defined(_WIN32)
    return _stricmp(pDst, pSrc);
#else
    return strcasecmp(pDst, pSrc);
#endif]=])
    pal792_replace_header_text("${overlay}/util/palInlineFuncs.h"
        [=[#if   defined(__unix__)
    // Compute the length of the destination string]=]
        [=[#if defined(_WIN32)
    strncat_s(pDst, sizeDst, pSrc, _TRUNCATE);
#elif defined(__unix__)
    // Compute the length of the destination string]=])
    pal792_replace_header_text("${overlay}/util/palInlineFuncs.h"
        [=[#if   defined(__unix__)
    pToken = strtok_r]=]
        [=[#if defined(_WIN32)
    pToken = strtok_s(str, delim, buf);
#elif defined(__unix__)
    pToken = strtok_r]=])

    pal792_replace_header_text("${overlay}/util/palEvent.h"
        [=[#if   defined(__unix__)
    /// On Linux, a handle to an OS event primitive]=]
        [=[#if defined(_WIN32)
    typedef void* EventHandle;
#elif defined(__unix__)
    /// On Linux, a handle to an OS event primitive]=])

    pal792_replace_header_text("${overlay}/core/palCmdBuffer.h"
        [=[    { return handle.win; }]=]
        [=[{
#if defined(_WIN32)
    return reinterpret_cast<UniquePresentKey>(handle);
#else
    return handle.win;
#endif
}]=])

    if(ARGC GREATER 2)
        cmake_language(CALL "${ARGV2}" "${overlay}")
    endif()
    foreach(header IN LISTS headers)
        get_filename_component(parent "${header}" DIRECTORY)
        file(MAKE_DIRECTORY "${published}/${parent}")
        file(COPY_FILE "${overlay}/${header}" "${published}/${header}" ONLY_IF_DIFFERENT)
    endforeach()

    add_library(${target} INTERFACE)
    target_compile_features(${target} INTERFACE cxx_std_20)
    target_compile_options(${target} INTERFACE /Zc:__cplusplus)
    target_compile_definitions(${target} INTERFACE
        PAL_CLIENT_INTERFACE_MAJOR_VERSION=792
        GPUOPEN_CLIENT_INTERFACE_MAJOR_VERSION=42
        PAL_CLIENT_OCL=1
        PAL_BUILD_RDF=1
        PAL_DEVELOPER_BUILD=0
        PAL_KMT_BUILD=1
        PAL_BUILD_GFX9=1
        PAL_BUILD_GFX11=1)
    target_include_directories(${target} SYSTEM INTERFACE
        "${published}" "${published}/core" "${published}/util")
endfunction()
