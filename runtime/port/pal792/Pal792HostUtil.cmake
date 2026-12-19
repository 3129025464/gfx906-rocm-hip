# Compile the client-side methods with the same PAL 792 headers as ROCclr.
# Separate the header usage requirements from the concrete library to avoid a
# dependency cycle between the public pal target and its implementation.
add_library(pal792_host_util STATIC
  "${CMAKE_CURRENT_LIST_DIR}/windows-util/Pal792Win32.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/windows-util/Pal792Formats.cpp"
  "${PAL792_SOURCE_DIR}/src/util/sysMemory.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../src/shared/amdgpu-windows-interop/pal/shared/metrohash/src/metrohash64.cpp")
target_link_libraries(pal792_host_util PRIVATE pal792_clr_headers onecore)
target_include_directories(pal792_host_util PRIVATE "${PAL792_SOURCE_DIR}/src")
target_link_libraries(pal INTERFACE pal792_host_util)
