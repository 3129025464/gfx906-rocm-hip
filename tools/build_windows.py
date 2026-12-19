"""Windows backend used by the cross-platform build.py entry point."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
PORT = ROOT / "runtime/port"
VENDOR = ROOT / "vendor"
TOOLS = ROOT / "tools"


def vcvars(vs):
    setup = (vs / 'VC/Auxiliary/Build/vcvars64.bat').resolve(strict=True)
    # Keep the user-supplied path in an environment variable, outside the CMD source text.
    environment = dict(os.environ, STRATA_VCVARS_PATH=str(setup), VSLANG='1033', PYTHONUTF8='1')
    cmd = os.environ['ComSpec']
    # CMD parses its remaining command as shell text rather than CommandLineToArgvW arguments.
    raw = subprocess.check_output('"' + cmd + '" /d /u /v:off /c call "%STRATA_VCVARS_PATH%" >nul && set',
                                  executable=cmd, env=environment)
    pairs = [s.split('=',1) for s in raw.decode('utf-16-le').splitlines() if s and '=' in s and not s.startswith('=')]
    return {k.upper():v for k,v in pairs}



def locate_vs():
    if os.environ.get("GFX906_VS"):
        return Path(os.environ["GFX906_VS"])
    where = Path(os.environ["ProgramFiles(x86)"]) / "Microsoft Visual Studio/Installer/vswhere.exe"
    if where.is_file():
        path = subprocess.check_output([
            where, "-utf8", "-latest", "-products", "*", "-requires",
            "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "Microsoft.VisualStudio.Component.VC.CMake.Project", "-property", "installationPath"
        ], encoding="utf-8").strip()
        if path:
            return Path(path)
    return Path(os.environ["ProgramFiles"]) / "Microsoft Visual Studio/18/Community"


def locate_sdk():
    if os.environ.get("GFX906_SDK"):
        return Path(os.environ["GFX906_SDK"])
    portable = ROOT / "sdk"
    if portable.is_dir():
        return portable
    return Path(os.environ["LOCALAPPDATA"]) / "StrataBuild/10.2.0/sdk"


def run_step(name, command, out, env):
    log = out / (name + ".log")
    print(f"{name} -> {log}", flush=True)
    with log.open("wb") as output:
        status = subprocess.run(command, cwd=ROOT, env=env, stdout=output, stderr=subprocess.STDOUT).returncode
    if status:
        print(log.read_text(encoding="utf-8", errors="replace")[-2600:], file=sys.stderr)
        raise SystemExit(status)
    report_build_diagnostics(log)


def report_build_diagnostics(log):
    pattern = re.compile(r"(?:CMake\s+)?(?:Warning|WARNING)|warning\s+C\d+|warning:", re.IGNORECASE)
    matches = [line for line in log.read_text(encoding="utf-8", errors="replace").splitlines()
               if pattern.search(line)]
    if matches:
        raise SystemExit("Build produced warnings, so no replacement package was staged:\n" + "\n".join(matches[:40]))


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def read_exports(path, llvm_readobj):
    result = subprocess.run(
        [str(llvm_readobj), "--coff-exports", str(path)],
        capture_output=True, text=True, encoding="utf-8", errors="replace", check=False,
    )
    if result.returncode:
        raise SystemExit(f"Cannot read PE exports from {path}:\n{result.stderr.strip()}")
    if "Format: COFF-x86-64" not in result.stdout.splitlines():
        raise SystemExit(f"Expected a 64-bit Windows DLL: {path}")
    exports = set()
    blocks = re.findall(r"^Export \{\s*$([\s\S]*?)^\}", result.stdout, re.MULTILINE)
    for block in blocks:
        ordinal = re.search(r"^\s+Ordinal: (\d+)\s*$", block, re.MULTILINE)
        name = re.search(r"^\s+Name: (.*)$", block, re.MULTILINE)
        rva = re.search(r"^\s+RVA: (0x[0-9a-fA-F]+|\d+)\s*$", block, re.MULTILINE)
        forwarded = re.search(r"^\s+ForwardedTo: (\S+)\s*$", block, re.MULTILINE)
        if not ordinal or not (rva or forwarded):
            raise SystemExit(f"Undecoded PE export in {path}: {block.strip()}")
        if forwarded or int(rva.group(1), 0):
            exports.add((int(ordinal.group(1)), name.group(1).strip() if name else None))
    if not exports:
        raise SystemExit(f"No PE exports were found in {path}")
    return exports


def stage_replacement(out, sdk, llvm_readobj):
    built = {
        "amdhip64_7.dll": out / "hipamd/src/amdhip64_7.dll",
        "amd_comgr0717.dll": out / "hipamd/src/amd_comgr0717.dll",
        "hiprtc0717.dll": out / "hipamd/src/hiprtc/hiprtc0717.dll",
        "hiprtc-builtins0717.dll": out / "hipamd/src/hiprtc/hiprtc-builtins0717.dll",
        "rocm_kpack.dll": sdk / "bin/rocm_kpack.dll",
    }
    reference = {
        "amdhip64_7.dll": sdk / "bin/amdhip64_7.dll",
        "amd_comgr0717.dll": sdk / "bin/amd_comgr.dll",
        "hiprtc0717.dll": sdk / "bin/hiprtc0717.dll",
        "hiprtc-builtins0717.dll": sdk / "bin/hiprtc-builtins0717.dll",
    }
    manifest = {
        "schema_version": 1,
        "platform": "windows-x64",
        "device_architecture": "gfx906",
        "rocm_version": "10.2.0",
        "hip_version": "7.17",
        "replacement_directory": "bin",
        "files": {},
    }

    for name in ("amdhip64_7.dll", "hiprtc0717.dll", "hiprtc-builtins0717.dll"):
        actual_exports = read_exports(built[name], llvm_readobj)
        official_exports = read_exports(reference[name], llvm_readobj)
        missing = official_exports - actual_exports
        if missing:
            sample = sorted(missing, key=str)[:12]
            raise SystemExit(f"{name} is missing official export names or ordinals: {sample}")
        manifest["files"][name] = {
            "sha256": sha256_file(built[name]),
            "bytes": built[name].stat().st_size,
            "official_export_entries": len(official_exports),
            "built_export_entries": len(actual_exports),
        }

    if sha256_file(built["amd_comgr0717.dll"]) != sha256_file(reference["amd_comgr0717.dll"]):
        raise SystemExit("The amd_comgr0717.dll runtime alias differs from the locked ROCm SDK file")
    manifest["files"]["amd_comgr0717.dll"] = {
        "sha256": sha256_file(built["amd_comgr0717.dll"]),
        "bytes": built["amd_comgr0717.dll"].stat().st_size,
        "official_reference": "amd_comgr.dll",
        "official_sha256_match": True,
    }
    core_lock = json.loads((ROOT / "runtime/provenance/stable-core-runtime.json").read_text(encoding="utf-8"))
    kpack_record = core_lock["_rocm_sdk_core/bin/rocm_kpack.dll"]
    kpack = built["rocm_kpack.dll"]
    if kpack.stat().st_size != kpack_record["size"] or sha256_file(kpack) != kpack_record["sha256"]:
        raise SystemExit("The rocm_kpack.dll runtime dependency differs from the locked ROCm SDK file")
    manifest["files"]["rocm_kpack.dll"] = {
        "sha256": sha256_file(kpack),
        "bytes": kpack.stat().st_size,
        "official_reference": "rocm_kpack.dll",
        "official_sha256_match": True,
    }

    stage = out / "replacement-kit/bin"
    stage.mkdir(parents=True, exist_ok=True)
    for name, source in built.items():
        (stage / name).write_bytes(source.read_bytes())
    kit = stage.parent
    (kit / "replacement-manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    print(f"Drop-in Windows runtime staged at {stage}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vs", type=Path)
    parser.add_argument("--sdk", type=Path)
    parser.add_argument("--out", type=Path, default=ROOT / "build/hip")
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--check", action="store_true", help="Check input paths without building")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    vs = (args.vs or locate_vs()).resolve()
    sdk = (args.sdk or locate_sdk()).resolve()
    out = args.out.resolve()
    cm = vs / "Common7/IDE/CommonExtensions/Microsoft/CMake"
    cmake = cm / "CMake/bin/cmake.exe"
    ninja = cm / "Ninja/ninja.exe"
    wkmi = VENDOR / "wkmi.lib"
    pointer = PORT / "src/shared/amdgpu-windows-interop/wkmi/win/lib/wkmi.lib.dvc"
    needed = [
        vs / "VC/Auxiliary/Build/vcvars64.bat", cmake, ninja, wkmi, pointer,
        PORT / "pal792-official/windows-gfx906.cmake", PORT / "src/projects/clr/CMakeLists.txt",
        VENDOR / "hip_ccob_zlib/CMakeLists.txt", VENDOR / "hip_ccob_zstd/build/cmake/CMakeLists.txt",
        VENDOR / "strata_vulkan_headers/include/vulkan/vulkan_core.h",
        TOOLS / "zstd-cmake-policy.cmake", TOOLS / "msvc-ninja-includes.cmake",
        sdk / "lib/llvm/bin/clang.exe", sdk / "lib/llvm/bin/llvm-readobj.exe",
        sdk / "lib/llvm/amdgcn/bitcode/ockl.bc", sdk / "bin/amd_comgr.dll",
        sdk / "bin/amdhip64_7.dll", sdk / "bin/hiprtc0717.dll", sdk / "bin/hiprtc-builtins0717.dll",
        sdk / "bin/rocm_kpack.dll",
        sdk / "include/hip/hip_version.h", sdk / "lib/cmake/amd_comgr/amd_comgr-config.cmake",
    ]
    missing = [str(p) for p in needed if not p.is_file()]
    if missing:
        sys.exit("Missing build inputs:\n" + "\n".join(missing))
    expected = re.search(r"md5:\s*([0-9a-f]{32})", pointer.read_text()).group(1)
    if hashlib.md5(wkmi.read_bytes()).hexdigest() != expected:
        sys.exit("WKMI library and AMD interop revision differ")
    version = (sdk / "include/hip/hip_version.h").read_text()
    for part, value in (("MAJOR", "7"), ("MINOR", "17")):
        if not re.search(r"#define\s+HIP_VERSION_" + part + r"\s+" + value + r"\b", version):
            sys.exit("This snapshot expects the HIP 7.17 headers from ROCm 10.2.0")
    print(f"Visual Studio: {vs}\nSDK: {sdk}\nBuild directory: {out}", flush=True)
    if args.check:
        return
    scratch = out / "tmp"
    scratch.mkdir(parents=True, exist_ok=True)
    env = vcvars(vs)
    # In this wheel the device libraries live below lib/llvm, not the SDK root.
    # Avoid redirecting ROCr's standalone clang commands to a system-wide HIP installation.
    env.pop("HIP_PATH", None)
    env.pop("ROCM_PATH", None)
    env.update(TEMP=str(scratch), TMP=str(scratch), STRATA_ROCR_WKMI_LIB=str(wkmi),
               HIP_DEVICE_LIB_PATH=str(sdk / "lib/llvm/amdgcn/bitcode"))
    paths = {
        "WKMI_LIB_PATH": wkmi, "CMAKE_MAKE_PROGRAM": ninja,
        "CMAKE_PROJECT_INCLUDE": TOOLS / "msvc-ninja-includes.cmake",
        "CMAKE_PROJECT_zstd_INCLUDE_BEFORE": TOOLS / "zstd-cmake-policy.cmake",
        "Python3_EXECUTABLE": Path(sys.executable), "CMAKE_INSTALL_PREFIX": out / "install",
        "ROCM_PATH": sdk, "CMAKE_PREFIX_PATH": sdk, "amd_comgr_DIR": sdk / "lib/cmake/amd_comgr",
        "LLVM_ROOT": sdk / "lib/llvm", "Clang_ROOT": sdk / "lib/llvm",
        "STRATA_VULKAN_INCLUDE_DIR": VENDOR / "strata_vulkan_headers/include",
        "FETCHCONTENT_SOURCE_DIR_HIP_CCOB_ZLIB": VENDOR / "hip_ccob_zlib",
        "FETCHCONTENT_SOURCE_DIR_HIP_CCOB_ZSTD": VENDOR / "hip_ccob_zstd",
    }
    configure = [cmake, "-S", PORT / "src/projects/clr", "-B", out, "-G", "Ninja",
                 "-C", PORT / "pal792-official/windows-gfx906.cmake",
                 "-UCMAKE_POLICY_DEFAULT_CMP0194", "-DCMAKE_POLICY_VERSION_MINIMUM=3.12",
                 "-Werror=dev", "-Werror=deprecated",
                 "-DCMAKE_COMPILE_WARNING_AS_ERROR=ON", "-DROCCLR_ENABLE_HSA=ON",
                 "-DFETCHCONTENT_FULLY_DISCONNECTED=ON"]
    configure.extend(f"-D{k}={v.as_posix()}" for k, v in paths.items())
    run_step("configure", configure, out, env)
    run_step("build", [cmake, "--build", out, "--target", "amdhip64", "hiprtc",
                       "hiprtc-builtins", "--parallel", str(args.jobs)], out, env)
    outputs = {}
    for name in ("amdhip64_7.dll", "hiprtc/hiprtc0717.dll", "hiprtc/hiprtc-builtins0717.dll"):
        path = out / "hipamd/src" / name
        with path.open("rb") as artifact:
            outputs[str(path)] = hashlib.file_digest(artifact, "sha256").hexdigest()
    result = json.dumps(outputs, indent=2)
    (out / "built-dlls.json").write_text(result + "\n", encoding="utf-8")
    report_build_diagnostics(out / "configure.log")
    report_build_diagnostics(out / "build.log")
    stage_replacement(out, sdk, sdk / "lib/llvm/bin/llvm-readobj.exe")
    print(result)


if __name__ == "__main__":
    main()
