// SPDX-License-Identifier: MIT
// These three implementations come from the ROCm SDK's opencl.bc. ROCclr's
// PAL KernelBlitManager uses the same functions and the same pointer pair.
extern void __amd_streamOpsWrite(__global uint*, __global ulong*, ulong);
extern void __amd_streamOpsIncrement(__global uint*, __global ulong*, ulong);
extern void __amd_streamOpsDecrement(__global uint*, __global ulong*, ulong);

__kernel void gfx906_stream_update(__global uint* low, __global ulong* wide,
                                   ulong value, uint operation) {
  if (operation == 0) __amd_streamOpsWrite(low, wide, value);
  else if (operation == 1) __amd_streamOpsIncrement(low, wide, value);
  else __amd_streamOpsDecrement(low, wide, value);
}

// One fenced PAL compute queue is shared by the adapter's HIP streams. Take
// one system-scope sample and retire the dispatch so a different stream can
// submit the write which satisfies this wait. Match amdblit.cl's predicates.
__kernel void gfx906_stream_test(__global atomic_uint* low, __global atomic_ulong* wide,
                                 ulong value, ulong mask, uint condition, __global uint* ready) {
  ulong sample;
  if (low) {
    sample = atomic_load_explicit(low, memory_order_relaxed, memory_scope_all_svm_devices);
    mask = (uint)mask;
    value = (uint)value;
  } else {
    sample = atomic_load_explicit(wide, memory_order_relaxed, memory_scope_all_svm_devices);
  }
  switch (condition) {
    case 0: *ready = (sample & mask) >= value; break;
    case 1: *ready = (sample & mask) == value; break;
    case 2: *ready = (sample & value & mask) != 0; break;
    case 3: *ready = ((sample | value) & mask) != mask; break;
  }
}
