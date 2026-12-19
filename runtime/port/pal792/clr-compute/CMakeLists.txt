# Build the same gfx906 arithmetic and staging code used by the PAL backend.
# The runtime consumes only the checked descriptor and instruction ranges.
find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
set(kernels "${CMAKE_CURRENT_LIST_DIR}/../kernels")
set(generated "${CMAKE_CURRENT_BINARY_DIR}/kernels")
set(llvm_bin "${ROCM_PATH}/lib/llvm/bin")
set(compiler "${llvm_bin}/clang++.exe")
set(rtc "${ROCM_PATH}/bin/hiprtc0717.dll")
set(arithmetic_header "${generated}/Pal57ProbeKernel.h")
add_custom_command(OUTPUT "${arithmetic_header}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${generated}"
  COMMAND "${Python3_EXECUTABLE}" "${kernels}/compile_check_kernel.py" --runtime "${ROCM_PATH}/bin" --out "${generated}"
  COMMAND "${Python3_EXECUTABLE}" "${kernels}/embed_kernel.py" check "${generated}/gfx906-check.hsaco" "${arithmetic_header}"
  DEPENDS "${rtc}" "${ROCM_PATH}/bin/hiprtc-builtins0717.dll" "${ROCM_PATH}/bin/amd_comgr.dll"
    "${kernels}/check_kernel.hip" "${kernels}/compile_check_kernel.py" "${kernels}/embed_kernel.py"
    "${kernels}/Pal57ProbeKernel.h.in"
  BYPRODUCTS "${generated}/gfx906-check.hsaco" "${generated}/kernel-build.log" "${generated}/kernel-build.json"
  COMMENT "Compiling the gfx906 arithmetic kernel with HIPRTC" VERBATIM)

pal792_add_windows_headers(pal792_compute_raw_headers "${PAL792_SOURCE_DIR}")
add_library(pal792_compute OBJECT ../Pal57DeviceProbe.cpp "${arithmetic_header}")
target_link_libraries(pal792_compute PRIVATE pal792_compute_raw_headers)
target_include_directories(pal792_compute PRIVATE "${generated}")
target_compile_options(pal792_compute PRIVATE /execution-charset:utf-8 /W4 /WX)
target_compile_definitions(pal792_compute PRIVATE STRATA_PAL792_CLR_COMPUTE=1)

if(STRATA_PAL792_PERSISTENT_RESOURCES)
  set(copy_header "${generated}/StagedCopy.h")
  set(copy_hsaco "${generated}/staged_copy.hsaco")
  add_custom_command(OUTPUT "${copy_header}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${generated}"
    COMMAND "${compiler}" -x hip --offload-device-only --no-gpu-bundle-output --offload-arch=gfx906 -mcode-object-version=4
      -nogpulib -nogpuinc -O2 -Werror -o "${copy_hsaco}" "${kernels}/staged_copy.hip"
    COMMAND "${Python3_EXECUTABLE}" "${kernels}/embed_kernel.py" copy "${copy_hsaco}" "${copy_header}"
    DEPENDS "${compiler}" "${kernels}/staged_copy.hip" "${kernels}/embed_kernel.py" "${kernels}/StagedCopy.h.in"
    BYPRODUCTS "${copy_hsaco}"
    COMMENT "Compiling the vectorized gfx906 staging kernel" VERBATIM)
  target_sources(pal792_compute PRIVATE "${copy_header}")
  target_compile_definitions(pal792_compute PRIVATE STRATA_PAL792_PERSISTENT_RESOURCES=1 STRATA_PAL792_STAGED_VRAM=1)
endif()
if(STRATA_PAL792_HSA_MODULES)
  if(NOT STRATA_PAL792_PERSISTENT_RESOURCES)
    message(FATAL_ERROR "HSA module loads require persistent PAL resources")
  endif()
  target_sources(pal792_compute PRIVATE ../clr-compute-modules/QwenProgram.cpp)
  target_include_directories(pal792_compute PRIVATE "${ROCM_PATH}/include")
  target_compile_definitions(pal792_compute PRIVATE STRATA_PAL792_HSA_MODULES=1)
endif()
