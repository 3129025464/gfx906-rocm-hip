"""Build the gfx906 diagnostic kernel with the official HIP 7.2.1 runtime compiler."""

import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runtime", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    runtime = args.runtime.resolve()
    args.out.mkdir(parents=True, exist_ok=True)

    with os.add_dll_directory(str(runtime)):
        rtc = ctypes.CDLL(str(runtime / "hiprtc0717.dll"))
        signatures = {
            "hiprtcVersion": [ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int)],
            "hiprtcCreateProgram": [ctypes.POINTER(ctypes.c_void_p), ctypes.c_char_p, ctypes.c_char_p,
                                   ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p],
            "hiprtcCompileProgram": [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_char_p)],
            "hiprtcGetProgramLogSize": [ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t)],
            "hiprtcGetProgramLog": [ctypes.c_void_p, ctypes.c_void_p],
            "hiprtcGetCodeSize": [ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t)],
            "hiprtcGetCode": [ctypes.c_void_p, ctypes.c_void_p],
            "hiprtcDestroyProgram": [ctypes.POINTER(ctypes.c_void_p)],
        }
        for name, arguments in signatures.items():
            function = getattr(rtc, name)
            function.argtypes = arguments
            function.restype = ctypes.c_int

        def check(status, operation):
            if status:
                raise RuntimeError(f"{operation} returned {status}")

        major, minor = ctypes.c_int(), ctypes.c_int()
        check(rtc.hiprtcVersion(ctypes.byref(major), ctypes.byref(minor)), "hiprtcVersion")
        source = (Path(__file__).parent / "check_kernel.hip").read_text(encoding="utf-8")
        # HIPRTC injects its built-in HIP definitions and does not need filesystem headers.
        source = source.replace("#include <hip/hip_runtime.h>\n", "")
        program = ctypes.c_void_p()
        check(rtc.hiprtcCreateProgram(ctypes.byref(program), source.encode(), b"check_kernel.hip",
                                     0, None, None), "hiprtcCreateProgram")
        try:
            options = (ctypes.c_char_p * 3)(b"--gpu-architecture=gfx906", b"-O2", b"-mcode-object-version=4")
            status = rtc.hiprtcCompileProgram(program, len(options), options)
            log_size = ctypes.c_size_t()
            check(rtc.hiprtcGetProgramLogSize(program, ctypes.byref(log_size)), "hiprtcGetProgramLogSize")
            log = ctypes.create_string_buffer(max(log_size.value, 1))
            check(rtc.hiprtcGetProgramLog(program, log), "hiprtcGetProgramLog")
            (args.out / "kernel-build.log").write_text(log.value.decode(errors="replace"), encoding="utf-8")
            check(status, "hiprtcCompileProgram")
            code_size = ctypes.c_size_t()
            check(rtc.hiprtcGetCodeSize(program, ctypes.byref(code_size)), "hiprtcGetCodeSize")
            code = ctypes.create_string_buffer(code_size.value)
            check(rtc.hiprtcGetCode(program, code), "hiprtcGetCode")
            output = args.out / "gfx906-check.hsaco"
            output.write_bytes(code.raw)
            report = {
                "compiler": "Windows HIPRTC (hiprtc0717.dll)",
                "hiprtc_api_version": f"{major.value}.{minor.value}",
                "compiler_dll": str(runtime / "hiprtc0717.dll"),
                "compiler_sha256": hashlib.sha256((runtime / "hiprtc0717.dll").read_bytes()).hexdigest(),
                "target": "gfx906",
                "code_object_version": 4,
                "kernel": output.name,
                "bytes": len(code.raw),
                "sha256": hashlib.sha256(code.raw).hexdigest(),
                "hardware_execution": "pending",
            }
            (args.out / "kernel-build.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(json.dumps(report, indent=2))
        finally:
            rtc.hiprtcDestroyProgram(ctypes.byref(program))


if __name__ == "__main__":
    main()
