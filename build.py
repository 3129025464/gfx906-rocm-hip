"""Build the shared gfx906 HIP runtime for Windows, Linux, or both."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


ROOT = Path(__file__).resolve().parent
CLR_SOURCE = ROOT / "runtime/port/src/projects/clr"
HIP_SOURCE = ROOT / "runtime/port/src/projects/hip"
WINDOWS_BACKEND = ROOT / "tools/build_windows.py"


def absolute_from_root(path):
    path = Path(path).expanduser()
    return (ROOT / path).resolve() if not path.is_absolute() else path.resolve()


def run_windows(args, check_only=False):
    if os.name != "nt":
        print("Windows builds require the native Windows MSVC and ROCm SDK toolchain.", file=sys.stderr)
        return 2

    command = [
        sys.executable,
        str(WINDOWS_BACKEND),
        "--out", str(absolute_from_root(args.windows_out)),
        "--jobs", str(args.jobs),
    ]
    if args.vs:
        command.extend(["--vs", str(absolute_from_root(args.vs))])
    if args.sdk:
        command.extend(["--sdk", str(absolute_from_root(args.sdk))])
    if check_only or args.check:
        command.append("--check")
    return subprocess.run(command, cwd=ROOT).returncode


def linux_preflight(args):
    missing = []
    cmake_command = os.environ.get("GFX906_CMAKE", "cmake")
    cmake = shutil.which(cmake_command)
    if not cmake:
        missing.append("CMake 3.27 or newer")
    else:
        version = subprocess.run(
            [cmake, "--version"], capture_output=True, text=True, check=False
        ).stdout
        match = re.search(r"cmake version (\d+)\.(\d+)", version)
        if not match or tuple(map(int, match.groups())) < (3, 27):
            missing.append("CMake 3.27 or newer")

    hip_common = absolute_from_root(args.hip_common_dir or HIP_SOURCE)
    rocm_prefix = Path(args.rocm_prefix).expanduser()
    if not rocm_prefix.is_dir():
        missing.append(f"ROCm 10.2.0 prefix directory: {rocm_prefix}")

    version_header = rocm_prefix / "include/hip/hip_version.h"
    if not version_header.is_file():
        missing.append(f"HIP 7.17 version header: {version_header}")
    else:
        version_text = version_header.read_text(encoding="utf-8", errors="replace")
        for part, value in (("MAJOR", "7"), ("MINOR", "17")):
            if not re.search(r"#define\s+HIP_VERSION_" + part + r"\s+" + value + r"\b", version_text):
                missing.append(f"HIP 7.17 version header: {version_header}")
                break

    if not (hip_common / "VERSION").is_file() or not (hip_common / "include/hip/hip_runtime.h").is_file():
        missing.append(f"HIP common source tree: {hip_common}")
    if not (CLR_SOURCE / "CMakeLists.txt").is_file():
        missing.append(f"Shared CLR source tree: {CLR_SOURCE}")
    if not (shutil.which("c++") or shutil.which("g++") or shutil.which("clang++")):
        missing.append("A Linux C++ compiler (c++, g++, or clang++)")
    if not shutil.which("nm"):
        missing.append("GNU or LLVM nm for HIP ABI comparison")
    if not any((rocm_prefix / libdir / "libamdhip64.so").is_file() for libdir in ("lib", "lib64")):
        missing.append(f"Installed ROCm HIP runtime reference under {rocm_prefix}/lib or lib64")
    try:
        __import__("CppHeaderParser")
    except ImportError:
        missing.append("Python package CppHeaderParser")

    if missing:
        print("Linux build prerequisites are missing:", file=sys.stderr)
        for item in missing:
            print(f"  - {item}", file=sys.stderr)
        return 1

    print(f"Linux source: {CLR_SOURCE}")
    print(f"HIP common source: {hip_common}")
    print(f"ROCm prefix: {rocm_prefix.resolve()}")
    print(f"Linux build directory: {absolute_from_root(args.linux_out)}")
    return 0


def file_sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def linux_exports(path):
    result = subprocess.run(
        ["nm", "-D", "--defined-only", "--format=posix", str(path)],
        capture_output=True, text=True, check=False,
    )
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or f"nm failed for {path}")
    return {line.split()[0] for line in result.stdout.splitlines() if len(line.split()) >= 2}


def stage_linux_replacement(install_prefix, rocm_prefix, out):
    install_lib = next((install_prefix / libdir for libdir in ("lib", "lib64")
                        if (install_prefix / libdir / "libamdhip64.so").is_file()), None)
    reference_lib = next((rocm_prefix / libdir for libdir in ("lib", "lib64")
                          if (rocm_prefix / libdir / "libamdhip64.so").is_file()), None)
    if install_lib is None or reference_lib is None:
        raise RuntimeError("Could not locate the built and official libamdhip64.so libraries")

    original_exports = linux_exports(reference_lib / "libamdhip64.so")
    built_exports = linux_exports(install_lib / "libamdhip64.so")
    missing = original_exports - built_exports
    if not original_exports or missing:
        sample = sorted(missing)[:20]
        raise RuntimeError(f"Built libamdhip64.so is missing official dynamic exports: {sample}")

    libraries = []
    for pattern in ("libamdhip64.so*", "libhiprtc.so*", "libhiprtc-builtins.so*"):
        libraries.extend(path for path in install_lib.glob(pattern) if path.is_file())
    libraries = sorted(set(libraries), key=lambda path: path.name)
    if not libraries or not any(path.name == "libamdhip64.so" for path in libraries):
        raise RuntimeError(f"No HIP runtime libraries were installed under {install_lib}")

    stage = out / "replacement-kit/lib"
    stage.mkdir(parents=True, exist_ok=True)
    records = {}
    for source in libraries:
        target = stage / source.name
        resolved = source.resolve()
        shutil.copy2(resolved, target)
        records[source.name] = {
            "sha256": file_sha256(target),
            "bytes": target.stat().st_size,
            "source": str(source),
        }
    records["libamdhip64.so"]["official_export_entries"] = len(original_exports)
    records["libamdhip64.so"]["built_export_entries"] = len(built_exports)
    manifest = {
        "schema_version": 1,
        "platform": "linux-x86_64",
        "device_architecture": "gfx906",
        "rocm_version": "10.2.0",
        "hip_version": "7.17",
        "replacement_directory": "lib",
        "files": records,
    }
    (stage.parent / "replacement-manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    print(f"Drop-in Linux runtime staged at {stage}")


def check_build_diagnostics(log):
    pattern = re.compile(r"(?:CMake\s+)?(?:Warning|WARNING)|warning\s+C\d+|warning:", re.IGNORECASE)
    matches = [line for line in log.read_text(encoding="utf-8", errors="replace").splitlines()
               if pattern.search(line)]
    if matches:
        raise RuntimeError("Build produced warnings, so no replacement package was staged:\n" + "\n".join(matches[:40]))


def run_linux(args, check_only=False):
    if os.name == "nt":
        return run_linux_in_wsl(args, check_only)

    if linux_preflight(args):
        return 1
    if check_only or args.check:
        return 0

    cmake = os.environ.get("GFX906_CMAKE", "cmake")
    hip_common = absolute_from_root(args.hip_common_dir or HIP_SOURCE)
    rocm_prefix = Path(args.rocm_prefix).expanduser().resolve()
    out = absolute_from_root(args.linux_out)
    install_prefix = out / "install"
    # Only release archives matching the bundled source lock can use the SDK patch.
    # Keep other source trees and SDKs on their own versioning path.
    lock = ROOT / "runtime/provenance/source-lock.json"
    manifest = rocm_prefix / "share/therock/therock_manifest.json"
    use_release_patch = False
    if hip_common.resolve() == HIP_SOURCE.resolve() and lock.is_file() and manifest.is_file():
        release = json.loads(lock.read_text(encoding="utf-8"))
        sdk = json.loads(manifest.read_text(encoding="utf-8"))
        use_release_patch = (
            sdk.get("rocm_version") == release["release"]
            and sdk.get("the_rock_commit") == release["therock_commit"]
            and any(module.get("submodule_name") == "rocm-systems"
                    and module.get("pin_sha") == release["rocm_systems_commit"]
                    for module in sdk.get("submodules", []))
        )
    configure = [
        cmake, "-S", str(CLR_SOURCE), "-B", str(out),
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_PREFIX_PATH={rocm_prefix}",
        f"-DCMAKE_INSTALL_PREFIX={install_prefix}",
        f"-DROCM_PATH={rocm_prefix}",
        f"-DHIP_COMMON_DIR={hip_common}",
        f"-DPython3_EXECUTABLE={sys.executable}",
        f"-DHIPCC_BIN_DIR={rocm_prefix / 'bin'}",
        "-DCLR_BUILD_HIP=ON",
        "-DCLR_BUILD_OCL=OFF",
        "-DHIP_PLATFORM=amd",
        "-DROCCLR_ENABLE_HSA=ON",
        "-DROCM_KPACK_ENABLED=ON",
        "-DGFX906_USE_RELEASE_PATCH=" + ("ON" if use_release_patch else "OFF"),
        "-DROCCLR_ENABLE_PAL=OFF",
        "-DSTRATA_PAL792_BRIDGE_DIR=",
        f"-DPROF_API_HEADER_PATH={rocm_prefix / 'include/roctracer/ext'}",
        f"-DCMAKE_CXX_FLAGS=-isystem{rocm_prefix / 'usr/include'}",
        "-DCMAKE_COMPILE_WARNING_AS_ERROR=ON",
        "-Werror=dev",
        "-Werror=deprecated",
    ]
    # The overlay repository version is not the version of the AMD sources.
    if not (CLR_SOURCE / ".git").exists():
        configure.append("-DCMAKE_DISABLE_FIND_PACKAGE_Git=TRUE")
    build = [cmake, "--build", str(out), "--parallel", str(args.jobs), "--target", "install"]
    out.mkdir(parents=True, exist_ok=True)
    for name, command in (("configure", configure), ("build", build)):
        log = out / f"{name}.log"
        print(f"{name} -> {log}", flush=True)
        with log.open("w", encoding="utf-8", errors="replace") as output:
            result = subprocess.run(command, cwd=ROOT, stdout=output, stderr=subprocess.STDOUT, check=False)
        if result.returncode:
            tail = log.read_text(encoding="utf-8", errors="replace")[-5000:]
            print(tail, file=sys.stderr)
            return result.returncode
        try:
            check_build_diagnostics(log)
        except RuntimeError as error:
            print(str(error), file=sys.stderr)
            return 1
    try:
        stage_linux_replacement(install_prefix, rocm_prefix, out)
    except (OSError, RuntimeError) as error:
        print(str(error), file=sys.stderr)
        return 1
    print(f"Linux HIP runtime installed under {install_prefix}")
    return 0


def wsl_path(path, distro):
    result = subprocess.run(
        ["wsl.exe", "-d", distro, "--exec", "wslpath", "-a", str(path)],
        capture_output=True, text=True, check=False,
    )
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or "wslpath failed")
    return result.stdout.strip()


def run_linux_in_wsl(args, check_only=False):
    distro = args.wsl_distro
    try:
        script = wsl_path(ROOT / "build.py", distro)
        out = wsl_path(absolute_from_root(args.linux_out), distro)
        hip_common = args.hip_common_dir
        if hip_common:
            hip_common = wsl_path(absolute_from_root(hip_common), distro)
    except (FileNotFoundError, RuntimeError) as error:
        print(f"Cannot access the WSL Linux build environment: {error}", file=sys.stderr)
        return 2

    command = [
        "wsl.exe", "-d", distro, "--exec", "python3", script,
        "--target", "linux", "--jobs", str(args.jobs),
        "--linux-out", out,
        "--rocm-prefix", args.rocm_prefix,
    ]
    if hip_common:
        command.extend(["--hip-common-dir", hip_common])
    if check_only or args.check:
        command.append("--check")
    return subprocess.run(command, cwd=ROOT).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--target", choices=("auto", "windows", "linux", "all"), default="auto")
    parser.add_argument("--windows-out", type=Path, default=ROOT / "build/unified/windows")
    parser.add_argument("--linux-out", type=Path, default=ROOT / "build/unified/linux")
    parser.add_argument("--vs", type=Path)
    parser.add_argument("--sdk", type=Path)
    parser.add_argument("--hip-common-dir", type=Path)
    parser.add_argument("--rocm-prefix", default=os.environ.get("ROCM_PATH", "/opt/rocm"))
    parser.add_argument("--wsl-distro", default=os.environ.get("GFX906_WSL_DISTRO", "Debian"))
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--check", action="store_true", help="Check build prerequisites without compiling")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")

    target = args.target
    if target == "auto":
        target = "windows" if os.name == "nt" else "linux"
    if target == "windows":
        return run_windows(args)
    if target == "linux":
        return run_linux(args)

    if os.name != "nt":
        print("The all target needs Windows MSVC and Linux ROCm toolchains. Run it on Windows with WSL enabled.", file=sys.stderr)
        return 2

    windows_status = run_windows(args, check_only=True)
    linux_status = run_linux(args, check_only=True)
    if windows_status or linux_status:
        print("Both platforms were checked before compilation. Resolve the prerequisite errors above, then run --target all again.", file=sys.stderr)
        return 1
    if args.check:
        print("Windows and Linux build prerequisites are available.")
        return 0

    windows_status = run_windows(args)
    if windows_status:
        return windows_status
    return run_linux(args)


if __name__ == "__main__":
    raise SystemExit(main())
