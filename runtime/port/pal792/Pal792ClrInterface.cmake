# CLR-facing Windows declarations omitted from the public PAL 841 source. The
# adapter must translate objects and arguments before calling the older binary.
function(pal792_copy_declarations output path first stop)
  file(READ "${path}" contents)
  string(FIND "${contents}" "${first}" start)
  if(start LESS 0)
    message(FATAL_ERROR "Missing ${first} in ${path}")
  endif()
  string(SUBSTRING "${contents}" ${start} -1 tail)
  string(FIND "${tail}" "${stop}" count)
  if(count LESS 1)
    message(FATAL_ERROR "Missing ${stop} after ${first} in ${path}")
  endif()
  string(SUBSTRING "${tail}" 0 ${count} declarations)
  set(${output} "${declarations}" PARENT_SCOPE)
endfunction()

function(pal792_add_clr_interface overlay windows)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${windows}/palDevice.h" "${windows}/palGpuMemory.h" "${windows}/palCmdBuffer.h")
  pal792_copy_declarations(export_info "${windows}/palGpuMemory.h"
    "struct GpuMemoryExportInfo\n{" "/**")
  pal792_copy_declarations(public_export_info "${overlay}/palGpuMemory.h"
    "struct GpuMemoryExportInfo\n{" "/**")
  pal792_replace_header_text("${overlay}/palGpuMemory.h" "${public_export_info}" "${export_info}")
  pal792_replace_header_text("${overlay}/palGpuMemory.h"
    "#if  PAL_AMDGPU_BUILD\n    /// Returns an OS-specific handle"
    "#if PAL_KMT_BUILD || PAL_AMDGPU_BUILD\n    /// Returns an OS-specific handle")

  pal792_copy_declarations(handle_types "${windows}/palDevice.h"
    "enum class ExternalObjectType : uint32" "\n#endif")
  pal792_copy_declarations(event_types "${windows}/palDevice.h"
    "enum class EventTrackingType : uint32" "\n#endif")
  pal792_replace_header_text("${overlay}/palDevice.h" "struct PageFaultStatus\n{"
    "${handle_types}\n\n${event_types}\n\nstruct PageFaultStatus\n{")
  pal792_replace_header_text("${overlay}/palDevice.h" "\nprotected:\n"
    [=[
    virtual Result RegisterEvent(const RegisterEventInfo& input, RegisterEventOutputInfo* output) = 0;
    virtual Result UnregisterEvent(const UnregisterEventInfo& input) = 0;
    virtual Result OpenExternalHandleFromName(const ExternalHandleInfo& info, OsExternalHandle* handle) = 0;

protected:
]=])
  pal792_replace_header_text("${overlay}/palQueue.h"
    "uint32 placeholder1                    :  1; ///< Reserved field. Set to 0."
    "uint32 aqlQueue                        :  1; ///< Compute queue processes AQL packets.")

  pal792_copy_declarations(aql_params "${windows}/palCmdBuffer.h"
    "struct DispatchAqlParams\n{" "/// This structure holds the parameters used during kernel dispatch.")
  # CLR 7.2 supplies the 64-byte v3+ AMDHSA descriptor. The backend translates
  # this contract independently of the legacy header's source-level type name.
  string(REGEX REPLACE "#if PAL_CLIENT_INTERFACE_MAJOR_VERSION >= 920\n([^\n]+)\n#else\n[^\n]+\n#endif" "\\1"
    aql_params "${aql_params}")
  if(aql_params MATCHES "amd_kernel_code_t|#if PAL_CLIENT_INTERFACE_MAJOR_VERSION")
    message(FATAL_ERROR "Unexpected kernel descriptor declaration in Windows PAL")
  endif()
  pal792_replace_header_text("${overlay}/palCmdBuffer.h" "typedef struct amd_kernel_code_s amd_kernel_code_t;"
    "typedef struct amd_kernel_code_s amd_kernel_code_t;\nnamespace llvm { namespace amdhsa { struct kernel_descriptor_t; } }")
  pal792_replace_header_text("${overlay}/palCmdBuffer.h" "struct InputAssemblyStateParams\n{"
    "${aql_params}\nstruct InputAssemblyStateParams\n{")
  # These virtual calls target our C++ wrapper only. In the driver image the
  # gfx906 AQL handler is a function pointer in each raw command buffer.
  pal792_replace_header_text("${overlay}/palCmdBuffer.h" "\nprotected:\n"
    [=[
    virtual void CmdVirtualQueueHandshake(gpusize parentState, uint32 newStateValue,
                                          gpusize parentChildCounter, gpusize signal,
                                          bool dedicatedQueue) = 0;
    virtual gpusize CmdVirtualQueueDispatcherStart() = 0;
    virtual void CmdVirtualQueueDispatcherEnd(gpusize signal, gpusize loopStart, uint32 numTemplates) = 0;
    virtual void CmdDispatchAql(const DispatchAqlParams& dispatch) = 0;
protected:
]=])
endfunction()
