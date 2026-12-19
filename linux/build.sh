#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
export ROCM_PATH="$(realpath "${ROCM_PATH:-/opt/rocm}")"
export PATH="$ROCM_PATH/bin:$ROCM_PATH/lib/llvm/bin:$PATH"
export LD_LIBRARY_PATH="$ROCM_PATH/lib:$ROCM_PATH/lib/rocm_sysdeps"
python3 build.py --target linux --rocm-prefix "$ROCM_PATH" --linux-out build/hip --jobs "${JOBS:-8}"
grep -qx 'ROCM_KPACK_ENABLED:BOOL=ON' build/hip/CMakeCache.txt
bash linux/build-probes.sh
