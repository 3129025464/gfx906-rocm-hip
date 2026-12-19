"""Materialize the locked ROCm 10.2 Windows development layout without a system installation."""
import hashlib
import json
from pathlib import Path, PurePosixPath
import posixpath
import shutil
import tarfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]


def unpack(inputs, stage):
    # Each link in the AMD development tar points to a concrete file in one of the wheels.
    with zipfile.ZipFile(inputs["core"]["path"]) as core, \
         zipfile.ZipFile(inputs["libraries"]["path"]) as libs, \
         zipfile.ZipFile(inputs["devel"]["path"]) as dev, \
         dev.open("rocm_sdk_devel/_devel.tar") as stream, \
         tarfile.open(fileobj=stream, mode="r|", bufsize=1024 * 1024) as tar:
        wheels = {"_rocm_sdk_core": core, "_rocm_sdk_libraries": libs}
        for member in tar:
            relative = PurePosixPath(member.name).relative_to("_rocm_sdk_devel")
            if ".." in relative.parts or "\\" in member.name or ":" in member.name:
                raise ValueError(member.name)
            if member.isdir() or relative.as_posix() == "__init__.py":
                continue
            path = stage / relative
            path.parent.mkdir(exist_ok=True, parents=True)
            if member.issym():
                target = posixpath.normpath(posixpath.join(posixpath.dirname(member.name),
                                                           member.linkname.replace("\\", "/")))
                source = wheels[target.split("/", 1)[0]].open(target)
            elif member.isfile():
                source = tar.extractfile(member)
            else:
                raise ValueError(member.name)
            with source, path.open("xb") as output:
                shutil.copyfileobj(source, output, 1024 * 1024)
    lock = json.loads((ROOT / "runtime/provenance/stable-core-runtime.json").read_text("utf8"))
    for name, info in lock.items():
        path = stage / name.removeprefix("_rocm_sdk_core/")
        with path.open("rb") as f:
            if hashlib.file_digest(f, "sha256").hexdigest() != info["sha256"]:
                raise ValueError(f"SDK layout mismatch: {path}")
