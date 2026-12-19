"""Build the Windows gfx906 GEMM library with ROCm 10.2's TensileLite generator."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


REVISION = "8faffed0f978198ccf6fcfbd57e8db6afc83f35f"
SOLUTION_HASH = "9cd969627a2259bbaddf963d765a56182b889f499b023b0ff4cd1285ff9df3e8"
LOGIC_PATH = Path("library/src/amd_detail/rocblaslt/src/Tensile/Logic/asm_full")
# Use the upstream problem descriptors. Only the gfx906 selection and solution are local.
REFERENCES = {
    "Ailk_Bljk": ("aldebaran/110CU/Equality/aldebaran_Cijk_Ailk_Bljk_HHS_BH.yaml",
                  "5dd0d688354178118fa2b8126ff4af8ea2665f4d0a75025589629eb42c902366"),
    "Alik_Bljk": ("aldebaran/110CU/Equality/aldebaran_Cijk_Alik_Bljk_HHS_BH.yaml",
                  "912250040cd7258adb199df830357001282b7a90db3a201e63593a0d33df8dc5"),
    "Ailk_Bjlk": ("aquavanjaram/gfx942/Equality/aquavanjaram_Cijk_Ailk_Bjlk_HHS_BH_UserArgs.yaml",
                  "dce28d476d355c1ce8e1b83cffc6c8705bab90166f9d02125737063c1de34155"),
    "Alik_Bjlk": ("aquavanjaram/gfx942/StreamK/gfx942_Cijk_Alik_Bjlk_HHS_BH_UserArgs.yaml",
                  "8c2e822afa1dade33739463412b4dcd486937bab9057292df7cabd60ddfd30c6"),
}
FP32_REFERENCE_HASHES = {
    "Ailk_Bjlk": "60666fb4b7f5669c928dee0e544bfcaf32fd2ab3ca4427af6d8c05bb691951d6",
    "Ailk_Bljk": "4d58ca011784319e5f55ca1d857f92c95886808841bc499b097b673dfe12c1f1",
    "Alik_Bjlk": "a5babc9fb6642d5559f2954517f0a4f145a6310b09febfdaed3dd027d4ab7a8a",
    "Alik_Bljk": "d0e0483a99f95c11c1a80fadf50dbfe45ad68e82a0273bed63e0b1bc39635dad",
}
DOT2_SOLUTION = {
    "SolutionIndex": 0,
    "EnableMatrixInstruction": False,
    "KernelLanguage": "Assembly",
    "ThreadTile": [2, 2],
    "WorkGroup": [8, 8, 1],
    "DepthU": 64,
    "MatrixInstruction": [],
    "VectorWidthA": 1,
    "VectorWidthB": 1,
    "LocalReadVectorWidth": 2,
    "GlobalReadVectorWidthA": 1,
    "GlobalReadVectorWidthB": 1,
    "StoreVectorWidth": 1,
    "PrefetchGlobalRead": 1,
    "PrefetchLocalRead": 0,
    "ScheduleIterAlg": 1,
    "ScheduleLocalWrite": 1,
    "GlobalSplitU": 1,
    "GlobalSplitUAlgorithm": "MultipleBuffer",
    "TransposeLDS": 2,
    "WaveSplitK": True,
    "StaggerU": 0,
    "SourceSwap": False,
}


def upstream_text(file, sha):
    content = file.read_bytes().replace(b"\r\n", b"\n")
    if hashlib.sha256(content).hexdigest() != sha:
        raise ValueError(f"Unexpected input {file}, expected rocm-libraries {REVISION}")
    return content.decode("utf-8")


def configure_generator(upstream, work, extended, grouped, mi200_precision=False):
    package = upstream / "tensilelite"
    shutil.copytree(package / "tensilelite", work / "tensilelite",
                    ignore=shutil.ignore_patterns("__pycache__", "Tests", "CustomKernels", "ductile"))
    shutil.copytree(package / "Tensile", work / "Tensile", ignore=shutil.ignore_patterns("__pycache__"))
    original = upstream_text(package / "tensilelite/SolutionStructs/Solution.py", SOLUTION_HASH)
    needle = 'state["ISA"] == IsaVersion(9,4,2) and state["ProblemType"]["DataType"].isHalf()'
    condition = ('(state["ISA"] == IsaVersion(9,4,2) or (state["ISA"] == IsaVersion(9,0,6)'
                 ' and isaInfoMap[state["ISA"]].asmCaps["v_dot2_f32_f16"])) and state["ProblemType"]["DataType"].isHalf()')
    if original.count(needle) != 1:
        raise ValueError("Cannot identify the upstream FP16 dot2 predicate")
    (work / "tensilelite/SolutionStructs/Solution.py").write_text(original.replace(needle, condition),
                                                                 encoding="utf-8", newline="\n")

    if extended:
        # This patch updates the existing upstream BF16 VALU component to its current
        # writer ABI and provides separate temporary registers for unpacked FP32 values.
        for name, sha in {
            "Components/MAC_BF16_HPA.py": "aca6862807b308e5d591eb2b851dc9ec8997e2aa354e79e8ab46b25e45e68192",
            "KernelWriter.py": "1ec274be55539d5ac6cace21cae6b8ab2e29ad0c74ca8211100e6abe7cb42d22",
            "KernelWriterAssembly.py": "8db01bd089b3eedd21ed569ec97e1bf1738632a90f02468332706f1778a62467",
        }.items():
            upstream_text(package / "tensilelite" / name, sha)
        patch = Path(__file__).with_name("hipblaslt_gfx906_bf16.patch")
        subprocess.run(["git", "apply", "--no-index", "--whitespace=nowarn", str(patch)], cwd=work, check=True)
    if grouped:
        upstream_text(package / "tensilelite/Components/Signature.py", "810ea173b61a1423037d960b34c3582ab5c8fe245abf326b9c8a06ef4c0d3cdc")
        patch = Path(__file__).with_name("hipblaslt_gfx906_grouped.patch")
        subprocess.run(["git", "apply", "--no-index", "--whitespace=nowarn", str(patch)], cwd=work, check=True)

    if mi200_precision:
        upstream_text(package / "tensilelite/Components/MAC_I8_HPA.py", "511ea364b31674ecae7b9b7827a62cbcd554aff6daacf8cab411c32a1024db75")
        patch = Path(__file__).with_name("hipblaslt_gfx906_int8.patch")
        subprocess.run(["git", "apply", "--no-index", "--whitespace=nowarn", str(patch)], cwd=work, check=True)


def write_logic(upstream, logic_dir, with_fp32, extended, grouped, mi200_precision=False):
    import yaml

    logic_dir.mkdir(parents=True)
    families = [(layout, file, sha, "HHS_BH", DOT2_SOLUTION)
                for layout, (file, sha) in REFERENCES.items()]
    if with_fp32 or extended:
        valu = {**DOT2_SOLUTION, "ThreadTile": [4, 4], "DepthU": 16, "LocalReadVectorWidth": 1,
                "ScheduleIterAlg": 0, "TransposeLDS": 0, "WaveSplitK": False}
        for layout, sha in FP32_REFERENCE_HASHES.items():
            file = f"aquavanjaram/gfx942/Equality/aquavanjaram_Cijk_{layout}_SB_UserArgs.yaml"
            families.append((layout, file, sha, "f32", valu))
    if extended:
        inputs = json.loads(Path(__file__).with_name("hipblaslt_gfx906_inputs.json").read_text(encoding="utf-8"))
        bf16 = {**valu, "DepthU": 32, "VectorWidthA": 2, "VectorWidthB": 2, "LocalReadVectorWidth": 2}
        for kind in (["bf16", "fused", "grouped"] if grouped else ["bf16", "fused"]):
            solution = bf16 if kind == "bf16" else DOT2_SOLUTION
            for row in inputs[kind]:
                families.append((row["layout"], row["path"], row["sha256"], kind, solution))
        if mi200_precision:
            int8 = {**valu, "VectorWidthA": 4, "VectorWidthB": 4, "LocalReadVectorWidth": 4}
            precisions = {"f16f32": DOT2_SOLUTION, "bf16f32": bf16, "f64": valu, "i8i32": int8, "i8i8": int8}
            for kind, solution in precisions.items():
                for row in inputs[kind]:
                    families.append((row["layout"], row["path"], row["sha256"], kind, solution))
    loader = getattr(yaml, "CSafeLoader", yaml.SafeLoader)
    for layout, file, sha, kind, solution in families:
        data = yaml.load(upstream_text(upstream / LOGIC_PATH / file, sha), Loader=loader)
        problem = data["ProblemType"]
        dtype = {"f32": (0, 0, 0), "bf16": (7, 7, 0), "f16f32": (4, 0, 0), "bf16f32": (7, 0, 0),
                 "f64": (1, 1, 1), "i8i32": (8, 6, 6), "i8i8": (8, 8, 6)}.get(kind, (4, 4, 0))
        if ((problem["DataType"], problem["DestDataType"], problem["ComputeDataType"]) != dtype
                or (kind not in ("f32", "f64") and not problem["HighPrecisionAccumulate"])
                or problem["TransposeA"] != layout.startswith("Alik")
                or problem["TransposeB"] != layout.endswith("Bjlk")):
            raise ValueError(f"Invalid {kind} problem descriptor in {file}")
        if kind != "grouped":
            problem.pop("SupportUserArgs", None)
        for key in ("MatchingProperty", "MatchingProperties", "GridBased", "GridBasedLogic", "GridBasedSelection", "TileSelection"):
            data.pop(key, None)
        # The bounds index pairs cover positive M, N, batch, and K sizes.
        data.update(ScheduleName="vega20", ArchitectureName="gfx906", CUCount=None, DeviceNames=[],
                    Solutions=[solution], PerfMetric="DeviceEfficiency", LibraryType="Range",
                    IndexOrder=list(range(8)), ExactLogic=[[[1, -1, 1, -1, 1, -1, 1, -1], [0, 0.0]]])
        dest = logic_dir / (f"vega20_Cijk_{layout}_HHS_BH.yaml" if kind == "HHS_BH" else f"vega20_{layout}_{kind}.yaml")
        dest.write_text(yaml.safe_dump(data, sort_keys=False), encoding="utf-8")


def build(upstream, sdk, out, paths, with_fp32, extended=False, grouped=False, mi200_precision=False):
    if out.exists() and any(out.iterdir()):
        raise ValueError(f"Choose an empty output directory: {out}")
    out.mkdir(parents=True, exist_ok=True)
    work = out / "generator"
    configure_generator(upstream, work, extended, grouped, mi200_precision)
    sys.path[:0] = [str(p.resolve()) for p in paths]
    write_logic(upstream, out / "logic", with_fp32, extended, grouped, mi200_precision)
    env = os.environ.copy()
    llvm_bin = sdk / "lib/llvm/bin"
    env.update(ROCM_PATH=str(sdk), HIP_DEVICE_LIB_PATH=str(sdk / "lib/llvm/amdgcn/bitcode"),
               TEMP=str(out / "tmp"), TMP=str(out / "tmp"))
    (out / "tmp").mkdir()
    env["PATH"] = os.pathsep.join([str(sdk / "bin"), str(llvm_bin), env.get("PATH", "")])
    search = [work, *paths, sdk / "lib/hipblaslt"]
    env["PYTHONPATH"] = os.pathsep.join(str(p.resolve()) for p in search)
    bootstrap = (
        "import os,sys,runpy; from pathlib import Path; sdk=Path(os.environ['ROCM_PATH']); "
        "loaded=[os.add_dll_directory(str(p)) for p in [sdk/'bin',sdk/'lib/llvm/bin']]; "
        "runpy.run_module('tensilelite.TensileCreateLibrary',run_name='__main__')"
    )
    # The Windows HIP module loader takes raw ELF images for this library.
    cmd = [sys.executable, "-B", "-X", "utf8", "-c", bootstrap, "--no-compress", "--architecture", "gfx906",
           "--no-enumerate", "--jobs", "1", str(out / "logic"), str(out), "HIP"]
    with (out / "build.log").open("w", encoding="utf-8") as log:
        subprocess.run(cmd, cwd=out, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
    directory = out / "library/gfx906"
    files = {}
    for file in sorted(directory.iterdir()):
        blob = file.read_bytes()
        if file.suffix in (".co", ".hsaco"):
            if blob[:4] != b"\x7fELF" or int.from_bytes(blob[18:20], "little") != 224:
                raise ValueError(f"{file} lacks an AMDGPU ELF")
        files[file.name] = {"sha256": hashlib.sha256(blob).hexdigest(), "bytes": len(blob)}
    kernels = (20 if grouped else 16) if extended else 8 if with_fp32 else 4
    if mi200_precision:
        kernels += 20
    if (len(files) != 2*kernels+3 or sum(name.endswith(".co") for name in files) != kernels
            or "TensileLibrary_lazy_gfx906.dat.zlib" not in files or "Kernels.so-000-gfx906.hsaco" not in files):
        raise ValueError("Generated library is missing gfx906 GEMM kernels, helpers or selection data")
    manifest = {"schema_version": 1, "target": "gfx906", "files": files}
    (out / "hipblaslt-gfx906-device.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(out / "hipblaslt-gfx906-device.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--upstream", type=Path, required=True, help=f"projects/hipblaslt from rocm-libraries {REVISION}")
    parser.add_argument("--sdk", type=Path, required=True, help="Unpacked ROCm 10.2 Windows SDK")
    parser.add_argument("--out", type=Path, required=True, help="Empty output directory")
    parser.add_argument("--extended", action="store_true", help="Include FP32, BF16 and FP16 bias/activation")
    parser.add_argument("--grouped", action="store_true", help="Also include grouped FP16 with device argument support")
    parser.add_argument("--mi200-precision", action="store_true", help="Add the MI200 FP64, FP16/BF16 to FP32, and two INT8 matrix types")
    parser.add_argument("--with-fp32", action="store_true", help="Include FP32 VALU GEMM alongside FP16 dot2")
    parser.add_argument("--python-path", type=Path, action="append", default=[],
                        help="Python build dependencies or the directory containing the SDK's rocisa package")
    args = parser.parse_args()
    build(args.upstream.resolve(), args.sdk.resolve(), args.out.resolve(), args.python_path, args.with_fp32,
          args.extended or args.grouped or args.mi200_precision, args.grouped or args.mi200_precision, args.mi200_precision)
