# Compile the pinned driver loader in the CLR target so it uses the same headers,
# C++ runtime and PAL compile definitions as its callers.
set(pal792_bridge_dir "${CMAKE_CURRENT_LIST_DIR}")
target_sources(rocclr PRIVATE "${pal792_bridge_dir}/Pal792Bridge.cpp")
target_link_libraries(rocclr PRIVATE bcrypt wintrust crypt32)

option(STRATA_PAL792_COMPUTE_DIAGNOSTIC "Build the experimental gfx906 buffer-transform entry point" OFF)
if(STRATA_PAL792_COMPUTE_DIAGNOSTIC)
  add_subdirectory("${pal792_bridge_dir}/clr-compute" "${CMAKE_CURRENT_BINARY_DIR}/compute")
endif()
