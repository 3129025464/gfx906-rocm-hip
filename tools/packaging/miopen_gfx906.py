"""Prepare AMD MIOpen's stock ECC-on tables and the tested Windows ECC-off FindDB."""
import argparse
import bz2
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import tempfile
from urllib.request import urlopen


REVISION = "8faffed0f978198ccf6fcfbd57e8db6afc83f35f"
ROOT = f"https://raw.githubusercontent.com/ROCm/rocm-libraries/{REVISION}/projects/miopen"
FIND_DB = "gfx906_60.HIP.fdb.txt"
PERF_DB = "gfx906_60.db.txt"
DEVICE_FIND_DB = "gfx906_nosramecc_60.HIP.fdb.txt"
DEVICE_FIND_SHA256 = "c001b32930f5f2a99c5ab23f5078ccff85ac9817de46fdabf4a899b178134152"
DEVICE_FIND_SOURCE = {
    "sramecc": "off",
    "compute_units": 60,
    "configurations": 1,
    "provider": "MIOpen Find (Windows gfx906)",
    "search": "normal (unrestricted)",
    "solvers": ["ConvAsm1x1U", "ConvBinWinogradRxS", "ConvBinWinogradRxSf2x3g1",
                "ConvBinWinogradRxSf3x2", "GemmFwd1x1_0_1"],
    "sha256": DEVICE_FIND_SHA256,
}
PERF_RECORDS = 147555
FIND_SHA256 = "5d21b210a44aa9e16b2901ff6944ff02a7b34ae77a32ff6bfd5a0c3051be960d"
PERF_SORTED_SHA256 = "60bfea37bf598c6b10698cbe3324fa7fc20e08a4d8ba8cb57b92d981d5f804d2"
SOURCE = {
    FIND_DB + ".bz2": ("src/kernels/" + FIND_DB + ".bz2", "a1bbbe00b3213e95eb595952be8e919602c77569a8ccba5f345b44f4bb5efba0"),
    "gfx906_60.db.bz2": ("src/kernels/gfx906_60.db.bz2", "8655128d8f76b2f60e6bfc62a54febf81d7d57f58798957c9a8122df677013bc"),
    "main.cpp": ("tools/sqlite2txt/main.cpp", "9cdad25f2dd88e68eab0ebf5d9f6b5c7adbb261ab5d748ac0a330f0a0e1dfe74"),
    "LICENSE.md": ("LICENSE.md", "f64af72ceda1fcee344f64d9dc7ebb0d3d46963d41ce2b82353858e4b59c4606"),
}


def sha256(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def check_database(path):
    if path.name == DEVICE_FIND_DB:
        if sha256(path) != DEVICE_FIND_SHA256:
            raise ValueError("Device FindDB differs from the hardware-tested configuration")
        return
    if path.name == FIND_DB:
        if sha256(path) != FIND_SHA256:
            raise ValueError("FindDB differs from the pinned AMD table")
        return
    # AMD sqlite2txt emits an unordered_map, whose iteration order depends on the STL.
    # Compare every serialized record independently of that order and host line endings.
    lines = sorted(path.read_bytes().splitlines())
    if hashlib.sha256(b"\n".join(lines) + b"\n").hexdigest() != PERF_SORTED_SHA256:
        raise ValueError("PerfDB records differ from the pinned AMD database")


def source_inputs(cache):
    cache.mkdir(parents=True, exist_ok=True)
    for name, (relative, digest) in SOURCE.items():
        destination = cache / name
        if destination.is_file():
            if sha256(destination) != digest:
                raise ValueError(f"Unexpected source contents: {destination}")
            continue
        with tempfile.NamedTemporaryFile(dir=cache, delete=False) as raw:
            tmp = Path(raw.name)
        try:
            with urlopen(f"{ROOT}/{relative}", timeout=60) as response, tmp.open("wb") as raw:
                shutil.copyfileobj(response, raw)
            if sha256(tmp) != digest:
                raise ValueError(f"Unexpected download digest for {relative}")
            tmp.replace(destination)
        finally:
            tmp.unlink(missing_ok=True)


def prepare(cache, output, compiler):
    cache = cache.resolve()
    output = output.resolve()
    source_inputs(cache)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        work = Path(tmp)
        (work / "sqlite3.h").write_text("#include <winsqlite/winsqlite3.h>\n", encoding="ascii")
        compile_env = dict(os.environ, TEMP=str(work), TMP=str(work))
        subprocess.run([str(compiler), "/nologo", "/std:c++20", "/Zc:static_assert", "/EHsc",
                        "/MT", "/O2", "/utf-8", "/I.", str(cache / "main.cpp"), "/Fe:sqlite2txt.exe",
                        "/link", "/INCREMENTAL:NO", "/Brepro", "winsqlite3.lib"],
                       cwd=work, env=compile_env, check=True)
        for name in (FIND_DB, "gfx906_60.db"):
            with bz2.open(cache / (name + ".bz2"), "rb") as source, (work / name).open("wb") as dest:
                shutil.copyfileobj(source, dest)
        db_path = work / "gfx906_60.db"
        with closing(sqlite3.connect(db_path.as_uri() + "?mode=ro", uri=True)) as db:
            if db.execute("PRAGMA quick_check").fetchone() != ("ok",):
                raise ValueError("Source performance database failed its integrity check")
            records = db.execute("SELECT count(*) FROM perf_db JOIN config ON config.id=perf_db.config").fetchone()[0]
        subprocess.run([str(work / "sqlite2txt.exe"), db_path.name, PERF_DB], cwd=work, check=True)
        with (work / PERF_DB).open(encoding="utf-8") as generated:
            emitted = sum(len(line.split("=", 1)[1].rstrip().split(";")) for line in generated)
        if records != PERF_RECORDS or records != emitted:
            raise ValueError(f"AMD sqlite2txt emitted {emitted} records for {records} source rows")
        # The unsuffixed AMD files are for the default (SRAM ECC enabled) target.
        # The no-ECC file is an independently measured Find result for one shape.
        source = Path(__file__).resolve().parent / "recipes" / "miopen" / DEVICE_FIND_DB
        (work / DEVICE_FIND_DB).write_bytes(source.read_bytes().replace(b"\r\n", b"\n"))
        names = (FIND_DB, PERF_DB, DEVICE_FIND_DB)
        for name in names:
            check_database(work / name)
        files = {name: {"sha256": sha256(work / name), "bytes": (work / name).stat().st_size}
                 for name in names}
        manifest = {"schema_version": 2, "revision": REVISION, "architecture": "gfx906",
                    "compute_units": 60, "files": files, "perf_records": records,
                    "official_tables_sramecc": "on", "device_find": DEVICE_FIND_SOURCE,
                    "source_sha256": {name: value[1] for name, value in SOURCE.items()}}
        for name in files:
            (work / name).replace(output / name)
        receipt = work / "miopen-system-databases.json"
        receipt.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        receipt.replace(output / receipt.name)
    return manifest


def verified_inputs(receipt):
    receipt = Path(receipt)
    data = json.loads(receipt.read_bytes())
    if (data.get("schema_version") != 2 or data.get("revision") != REVISION
            or data.get("architecture") != "gfx906" or data.get("compute_units") != 60
            or data.get("perf_records") != PERF_RECORDS
            or data.get("official_tables_sramecc") != "on" or data.get("device_find") != DEVICE_FIND_SOURCE
            or data.get("source_sha256") != {n: v[1] for n, v in SOURCE.items()}
            or set(data["files"]) != {FIND_DB, PERF_DB, DEVICE_FIND_DB}):
        raise ValueError("Unexpected MIOpen database receipt")
    entries = {}
    for name, expected in data["files"].items():
        file = receipt.parent / name
        if file.stat().st_size != expected["bytes"] or sha256(file) != expected["sha256"]:
            raise ValueError(f"MIOpen system database mismatch: {name}")
        check_database(file)
        entries["rocm/bin/" + name] = file
    return entries


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--compiler", type=Path, default=shutil.which("cl.exe"),
                        help="Run in an x64 MSVC developer environment to build AMD sqlite2txt")
    args = parser.parse_args()
    if not args.compiler:
        parser.error("Start an x64 MSVC developer environment or provide --compiler with its environment")
    print(json.dumps(prepare(args.cache, args.out, args.compiler), indent=2))
