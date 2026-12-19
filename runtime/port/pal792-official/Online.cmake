# Attach after both the raw PAL object target and ROCclr exist. The two targets
# intentionally compile against different PAL headers; only scalar IDs cross.
include("${CMAKE_CURRENT_LIST_DIR}/SdkComgr.cmake")
function(strata_official_pal)
  if(NOT TARGET pal792_compute OR NOT TARGET rocclr OR NOT TARGET amdhip64 OR NOT STRATA_PAL792_NATIVE_HOST OR NOT STRATA_PAL792_HSA_MODULES)
    message(FATAL_ERROR "The official-reference adapter requires Windows PAL, HSA modules and host registration")
  endif()
  strata_configure_sdk_comgr()
  set(src "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
  file(REAL_PATH "${src}/../pal792" legacy)
  file(REAL_PATH "${src}/../src/projects/clr" clr)
  set(probe "${legacy}/Pal57DeviceProbe.cpp")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${probe}")
  # ResourceState is intentionally private to its translation unit. Replace the
  # single host implementation include in the build tree and leave the pinned
  # 23.Q4 loader, PAL objects, relocation and submission machinery intact.
  file(READ "${probe}" raw)
  set(host_include "#include \"clr-host-memory/Pal792Host.inl\"")
  string(FIND "${raw}" "${host_include}" slot)
  if(slot LESS 0)
    message(FATAL_ERROR "Expected the PAL 792 host implementation include in ${probe}")
  endif()
  string(REPLACE "${host_include}" "#include \"OfficialHost.inl\"" RAW_BODY "${raw}")
  string(REPLACE "clr-compute/Pal792Resources.inl" "RawResourceOperations.inl" RAW_BODY "${RAW_BODY}")
  set(generated "${CMAKE_BINARY_DIR}/pal792-official/RawResources.cpp")
  configure_file("${src}/RawResources.cpp.in" "${generated}" @ONLY)
  get_target_property(sources pal792_compute SOURCES)
  list(FILTER sources EXCLUDE REGEX "(^|/)Pal57DeviceProbe[.]cpp$")
  set_property(TARGET pal792_compute PROPERTY SOURCES "${sources}")
  target_sources(pal792_compute PRIVATE "${generated}")
  target_include_directories(pal792_compute PRIVATE "${legacy}" "${legacy}/clr-compute" "${src}")
  target_compile_definitions(pal792_compute PRIVATE STRATA_PAL792_HIP_SVM_ADDRESS_RANGE=1 STRATA_PAL792_NATIVE_HOST=1)
  set(module "${legacy}/clr-compute-modules/OnlineModules.cpp")
  set(resources "${legacy}/clr-compute/Pal792Resources.inl")
  set(queue "${clr}/rocclr/platform/commandqueue.cpp")
  set(batch_out "${CMAKE_BINARY_DIR}/pal792-official")
  find_program(stream_clang NAMES clang HINTS "${LLVM_ROOT}/bin" NO_DEFAULT_PATH REQUIRED)
  set(stream_bc "${LLVM_ROOT}/amdgcn/bitcode")
  set(stream_image "${batch_out}/StreamShader.hsaco")
  set(stream_header "${batch_out}/StreamShader.inc")
  add_custom_command(OUTPUT "${stream_header}"
    BYPRODUCTS "${stream_image}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${batch_out}"
    COMMAND "${stream_clang}" -target amdgcn-amd-amdhsa -mcpu=gfx906 -mcode-object-version=6
            "-Wl,--build-id=none" -x cl -cl-std=CL2.0 -O2 "--rocm-device-lib-path=${stream_bc}"
            "${src}/StreamOps.cl" -o "${stream_image}"
    COMMAND "${CMAKE_COMMAND}" "-DINPUT=${stream_image}" "-DOUTPUT=${stream_header}"
            -P "${src}/EmbedStreamShader.cmake"
    DEPENDS "${src}/StreamOps.cl" "${src}/EmbedStreamShader.cmake" "${stream_clang}"
            "${stream_bc}/opencl.bc" "${stream_bc}/ockl.bc" VERBATIM)
  set(stream_cpp "${src}/StreamValues.cpp")
  set(heap_image "${batch_out}/DeviceHeap.hsaco")
  set(heap_header "${batch_out}/DeviceHeap.inc")
  add_custom_command(OUTPUT "${heap_header}"
    BYPRODUCTS "${heap_image}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${batch_out}"
    COMMAND "${stream_clang}" -target amdgcn-amd-amdhsa -mcpu=gfx906 -mcode-object-version=6
            "-Wl,--build-id=none" -x cl -cl-std=CL2.0 -O2 "--rocm-device-lib-path=${stream_bc}"
            "${src}/DeviceHeap.cl" -o "${heap_image}"
    COMMAND "${CMAKE_COMMAND}" "-DINPUT=${heap_image}" "-DOUTPUT=${heap_header}" -DSYMBOL=heapShader
            -P "${src}/EmbedStreamShader.cmake"
    DEPENDS "${src}/DeviceHeap.cl" "${src}/EmbedStreamShader.cmake" "${stream_clang}"
            "${stream_bc}/ockl.bc" VERBATIM)
  add_custom_target(strata_gfx906_heap_shader DEPENDS "${heap_header}")
  add_dependencies(rocclr strata_gfx906_heap_shader)
  set_property(SOURCE "${src}/Device.cpp" TARGET_DIRECTORY rocclr APPEND PROPERTY
    INCLUDE_DIRECTORIES "${batch_out}")
  add_custom_target(strata_gfx906_stream_shader DEPENDS "${stream_header}")
  add_dependencies(rocclr strata_gfx906_stream_shader)
  target_sources(rocclr PRIVATE "${stream_cpp}")
  set_property(SOURCE "${stream_cpp}" TARGET_DIRECTORY rocclr APPEND PROPERTY
    INCLUDE_DIRECTORIES "${batch_out}" "${ROCM_PATH}/include")
  set_property(SOURCE "${stream_cpp}" TARGET_DIRECTORY rocclr APPEND PROPERTY
    COMPILE_DEFINITIONS __HIP_PLATFORM_AMD__=1)
  set(batch_outputs "${batch_out}/commandqueue.cpp" "${batch_out}/OnlineModules.cpp" "${batch_out}/RawResourceOperations.inl")
  add_custom_command(OUTPUT ${batch_outputs}
    COMMAND "${Python3_EXECUTABLE}" "${src}/PrepareBatchSources.py" "${queue}" "${module}" "${resources}" "${batch_out}"
    DEPENDS "${queue}" "${module}" "${resources}" "${src}/PrepareBatchSources.py"
    COMMENT "Preparing gfx906 queue and submission sources" VERBATIM)
  add_custom_target(strata_prepare_gfx906_sources DEPENDS ${batch_outputs})
  add_dependencies(pal792_compute strata_prepare_gfx906_sources)
  add_dependencies(rocclr strata_prepare_gfx906_sources)
  get_target_property(rocclr_sources rocclr SOURCES)
  list(FILTER rocclr_sources EXCLUDE REGEX "(^|/)commandqueue[.]cpp$")
  set_property(TARGET rocclr PROPERTY SOURCES "${rocclr_sources}")
  target_sources(rocclr PRIVATE "${src}/PalDeviceEntry.cpp" "${src}/Device.cpp" "${src}/Queue.cpp" "${src}/Memory.cpp"
    "${legacy}/online/Pal792Registration.cpp" "${batch_out}/OnlineModules.cpp" "${batch_out}/commandqueue.cpp")
  target_include_directories(rocclr PRIVATE "${src}" "${legacy}/online" "${legacy}/clr-compute" "${legacy}/clr-compute-modules")
  set_property(SOURCE "${clr}/hipamd/src/hip_memory.cpp" TARGET_DIRECTORY amdhip64 APPEND PROPERTY COMPILE_DEFINITIONS STRATA_PAL792_CHECK_SYNC_TRANSFER=1)
  # All users of the ROCclr Event/HostQueue layout must see the same definition.
  target_compile_definitions(rocclr PUBLIC STRATA_PAL792_STREAM_ERRORS=1)
  target_compile_definitions(amdhip64 PRIVATE STRATA_PAL792_STREAM_ERRORS=1)
  target_sources(rocclr PRIVATE "${src}/Win32Vmm.cpp" "${src}/Win32PageMapping.cpp" "${src}/Win32Pool.cpp"
                                "${src}/Win32SharedImage.cpp" "${src}/Win32ImageDescriptors.cpp")
  # The Windows loader is resolved dynamically. Only Khronos headers are needed.
  find_path(STRATA_VULKAN_INCLUDE_DIR vulkan/vulkan.h HINTS ENV VULKAN_SDK PATH_SUFFIXES include Include)

  if(STRATA_VULKAN_INCLUDE_DIR AND EXISTS "${STRATA_VULKAN_INCLUDE_DIR}/vulkan/vulkan_core.h")
    file(STRINGS "${STRATA_VULKAN_INCLUDE_DIR}/vulkan/vulkan_core.h" strata_descriptor_extension
      REGEX "^#define VK_EXT_descriptor_buffer +1")
  endif()
  if(NOT strata_descriptor_extension)
    include(FetchContent)
    FetchContent_Declare(strata_vulkan_headers
      URL "https://codeload.github.com/KhronosGroup/Vulkan-Headers/tar.gz/refs/tags/v1.4.328"
      URL_HASH SHA256=3ad56d387179b47dd632432ccf989bbb69773e1d732692b7bbad9c4d36aa1304
      SOURCE_SUBDIR strata_headers_only)
    FetchContent_MakeAvailable(strata_vulkan_headers)
    set(STRATA_VULKAN_INCLUDE_DIR "${strata_vulkan_headers_SOURCE_DIR}/include")
  endif()
  set_property(SOURCE "${src}/Win32ImageDescriptors.cpp" TARGET_DIRECTORY rocclr APPEND PROPERTY
    INCLUDE_DIRECTORIES "${STRATA_VULKAN_INCLUDE_DIR}")
  target_compile_definitions(amdhip64 PRIVATE STRATA_PAL792_WIN32_VMM=1)
  set(rocr "${src}/../src/projects/rocr-runtime/runtime/hsa-runtime")
  set(image_sources "${src}/Image.cpp" "${rocr}/image/image_lut_kv.cpp")
  target_sources(rocclr PRIVATE ${image_sources})
  set_property(SOURCE ${image_sources} TARGET_DIRECTORY rocclr APPEND PROPERTY
    INCLUDE_DIRECTORIES "${rocr}" "${rocr}/image")
  set_property(SOURCE ${image_sources} TARGET_DIRECTORY rocclr APPEND PROPERTY COMPILE_DEFINITIONS LITTLEENDIAN_CPU=1)
  target_include_directories(amdhip64 PRIVATE "${src}")
  target_sources(rocclr PRIVATE "${src}/ManagedRanges.cpp")
  target_link_libraries(amdhip64 PRIVATE d3d12 dxgi gdi32 bcrypt)
endfunction()
cmake_language(DEFER CALL strata_official_pal)
