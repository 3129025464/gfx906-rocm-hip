#!/usr/bin/env bash
# No network, model, fixed PCI address or GPU identity override required.
set -euo pipefail
ulimit -c 0
root=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
cd "$root"
export LD_LIBRARY_PATH="$root/lib" ROCM_PATH="$root" ROCBLAS_TENSILE_LIBPATH="$root/lib/rocblas/library"
if [[ -v HSA_OVERRIDE_GFX_VERSION ]]; then echo 'Remove HSA_OVERRIDE_GFX_VERSION first.' >&2; exit 1; fi
case "${1:-}" in
  --peer) exec timeout 180 validation/linux-peer ;;
  --staged) exec timeout 180 validation/staged-transfer ;;
  '') set -- 0 1 ;;
esac
if (( $# > 2 )); then echo 'Specify one or two visible GPU ordinals.' >&2; exit 2; fi
declare -A pci=()
run() {
    local exe=$1 card=$2 test=$3 result
    result=$(timeout 120 "validation/$exe" "$card" "$test") || { printf '%s\n' "$result"; return 1; }
    printf '%s\n' "$result"
    grep -qx 'RESULT=PASS' <<< "$result"
    grep -qF "device=$card pci=${pci[$card]} " <<< "$result"
    if [[ $exe == runtime-probe ]]; then
        grep -qE ' arch=gfx906(:[^ ]*)? wave=64 ' <<< "$result"
        grep -qF "library=$root/lib/libamdhip64.so.7 " <<< "$result"
    elif [[ $exe == gemmex ]]; then
        [[ $(grep -c ' guards=32 PASS$' <<< "$result") == 2 ]]
    fi
}
for gpu in "$@"; do
    [[ $gpu =~ ^(0|[1-9][0-9]*)$ ]] || exit 2
    info=$(timeout 120 validation/runtime-probe "$gpu" basic)
    [[ $info =~ device=$gpu[[:space:]]pci=([[:xdigit:]:.]+)[[:space:]] ]] || exit 1
    bus=${BASH_REMATCH[1]}
    for prev in "${pci[@]}"; do [[ $prev != "$bus" ]] || { echo 'Repeated GPU' >&2; exit 1; }; done
    pci[$gpu]=$bus
    for t in basic streams graph host-mapped host-register pitched atomic texture managed mempool rtc coop coop-module; do
        run runtime-probe "$gpu" "$t"
    done
    for t in hipblas rocblas fp16 fft rng solver; do run math-probe "$gpu" "$t"; done
done
pids=()
for gpu in "$@"; do run runtime-probe "$gpu" stress & pids+=("$!"); done
rc=0
for pid in "${pids[@]}"; do wait "$pid" || rc=1; done
if ((rc)); then exit 1; fi
printf 'HIP_AND_MATH=%d/%d\n' "$((20*$#))" "$((20*$#))"
for gpu in "$@"; do for dtype in fp16 bf16; do run gemmex "$gpu" "$dtype"; done; done
printf 'GEMMEX=%d/%d\n' "$((4*$#))" "$((4*$#))"
