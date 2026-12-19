# Keep the SDK's exported names and ordinals while using a distinct DLL name
# for both PE imports and ROCclr's run-time symbol lookup.
function(strata_configure_sdk_comgr)
  get_target_property(sdk_dll amd_comgr IMPORTED_LOCATION_RELEASE)
  get_target_property(hip_dir amdhip64 BINARY_DIR)
  set(alias_dir "${CMAKE_BINARY_DIR}/pal792-official/comgr")
  file(MAKE_DIRECTORY "${alias_dir}")
  set(definition "${alias_dir}/amd_comgr0717.def")
  set(implib "${alias_dir}/amd_comgr0717.lib")
  set(alias_dll "${hip_dir}/${COMGR_DLL_NAME}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${sdk_dll}")
  execute_process(COMMAND "${LLVM_ROOT}/bin/llvm-readobj.exe" --coff-exports "${sdk_dll}"
    OUTPUT_VARIABLE exports COMMAND_ERROR_IS_FATAL ANY ENCODING UTF-8)
  set(entry "Ordinal: ([0-9]+)[\r\n]+[ \t]*Name: (amd_comgr_[A-Za-z0-9_]+)")
  string(REGEX MATCHALL "${entry}" rows "${exports}")
  if(NOT rows)
    message(FATAL_ERROR "No named COMGR exports in ${sdk_dll}")
  endif()
  set(text "LIBRARY ${COMGR_DLL_NAME}\nEXPORTS\n")
  foreach(row IN LISTS rows)
    string(REGEX REPLACE "${entry}" "  \\2 @\\1\n" line "${row}")
    string(APPEND text "${line}")
  endforeach()
  file(GENERATE OUTPUT "${definition}" CONTENT "${text}")
  add_custom_command(OUTPUT "${implib}" "${alias_dll}"
    COMMAND "${CMAKE_AR}" /NOLOGO /MACHINE:X64 "/DEF:${definition}" "/OUT:${implib}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${sdk_dll}" "${alias_dll}"
    DEPENDS "${definition}" "${sdk_dll}"
    COMMENT "Preparing the private SDK COMGR import library and runtime" VERBATIM)
  add_custom_target(strata_sdk_comgr DEPENDS "${implib}" "${alias_dll}")
  add_dependencies(amd_comgr strata_sdk_comgr)
  set_property(TARGET amd_comgr PROPERTY IMPORTED_IMPLIB_RELEASE "${implib}")
  install(FILES "${sdk_dll}" DESTINATION bin RENAME "${COMGR_DLL_NAME}")
endfunction()
