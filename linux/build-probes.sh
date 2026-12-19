#!/usr/bin/env bash
# Compile model-free probes using the SDK development symlinks. The acceptance
# script sets library resolution to the newly built runtime, not to this SDK.
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
sdk=$(realpath "${ROCM_PATH:-/opt/rocm}")
export ROCM_PATH="$sdk" HIP_PATH="$sdk" HIP_PLATFORM=amd
export PATH="$sdk/bin:$sdk/lib/llvm/bin:$PATH" LD_LIBRARY_PATH="$sdk/lib:$sdk/lib/rocm_sysdeps"
out=build/probes
mkdir -p "$out"
flags=(--offload-arch=gfx906 -O2 -std=c++17 -fno-rtlib-add-rpath -L"$sdk/lib" -Wl,-rpath-link,"$sdk/lib")
hipcc "${flags[@]}" probes/runtime-probe.hip -lhiprtc -ldl -o "$out/runtime-probe"
hipcc "${flags[@]}" probes/math-probe.hip -lhipblas -lrocblas -lrocfft -lrocrand -lrocsolver -o "$out/math-probe"
hipcc "${flags[@]}" probes/gemmex.hip -lhipblas -o "$out/gemmex"
hipcc "${flags[@]}" probes/staged-transfer.hip -o "$out/staged-transfer"
hipcc "${flags[@]}" probes/linux-peer.hip -lhsa-runtime64 -ldl -o "$out/linux-peer"
