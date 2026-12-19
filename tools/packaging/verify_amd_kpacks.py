"""Exercise AMD's kpack loader on each HIPK registration in the staged Windows math libraries."""

import argparse
import ctypes as ct
import hashlib
import json
import os
from pathlib import Path
import struct


def registrations(binary):
    with binary.open("rb") as stream:
        stream.seek(0x3C)
        pe_offset, = struct.unpack("<I", stream.read(4))
        stream.seek(pe_offset)
        if stream.read(4) != b"PE\0\0":
            raise ValueError(f"Invalid PE signature in {binary}")
        machine, count, _, _, _, optional_size, _ = struct.unpack("<HHIIIHH", stream.read(20))
        optional = stream.read(optional_size)
        if machine != 0x8664 or struct.unpack_from("<H", optional)[0] != 0x20B:
            raise ValueError(f"Expected an x64 PE in {binary}")
        base, = struct.unpack_from("<Q", optional, 24)
        sections = {}
        for _ in range(count):
            name, vsize, rva, size, offset = struct.unpack("<8sIIII16x", stream.read(40))
            sections[name.rstrip(b"\0")] = (rva, vsize, size, offset)
        if b".kpackrf" not in sections:
            return []
        wrapper_rva, wrapper_length, wrapper_size, wrapper_offset = sections[b".hipFatB"]
        meta_rva, meta_length, meta_size, meta_offset = sections[b".kpackrf"]
        if wrapper_length > wrapper_size or meta_length > meta_size or wrapper_length % 24:
            raise ValueError(f"Invalid HIPK section size in {binary}")
        stream.seek(meta_offset)
        metadata = stream.read(meta_length)
        stream.seek(wrapper_offset)
        result = []
        for magic, version, address, index in struct.iter_unpack("<IIQQ", stream.read(wrapper_length)):
            if magic != 0x4B504948 or version != 1 or not meta_rva <= address - base < meta_rva + meta_length:
                raise ValueError(f"Unexpected HIPK registration in {binary} at {wrapper_rva:#x}")
            result.append((metadata[address - base - meta_rva:], index))
        return result


def check_inputs(root, provenance, files):
    entries = json.loads(provenance.read_bytes())["canonical_files"]
    for path in files:
        with path.open("rb") as stream:
            actual = hashlib.file_digest(stream, "sha256").hexdigest()
        key = path.relative_to(root).as_posix()
        if actual != entries[key]["sha256"]:
            raise ValueError(f"{path} differs from {provenance}")


def verify(root, provenance):
    for name in ("ROCM_KPACK_PATH", "ROCM_KPACK_PATH_PREFIX", "ROCM_KPACK_DISABLE"):
        if os.environ.get(name):
            raise ValueError(f"Unset {name} to check only the given runtime")
    loader = root / "bin" / "rocm_kpack.dll"
    packs = sorted((root / "rocm" / ".kpack").glob("*gfx906.kpack"))
    if not packs:
        raise ValueError("No gfx906 kpack archives found")
    libraries = {}
    for binary in sorted((root / "rocm" / "bin").rglob("*.dll")):
        rows = registrations(binary)
        if rows:
            libraries[binary] = rows
    if not libraries:
        raise ValueError("No HIPK registrations found")
    if provenance:
        check_inputs(root, provenance, [loader, *packs, *libraries])
    api = ct.CDLL(str(loader))
    ptr = ct.c_void_p
    size = ct.c_size_t
    text = ct.c_char_p
    api.kpack_cache_create.argtypes = [ct.POINTER(ptr)]
    api.kpack_cache_destroy.argtypes = [ptr]
    api.kpack_cache_destroy.restype = None
    api.kpack_load_code_object.argtypes = [ptr, ptr, text, ct.c_uint32, ct.POINTER(text), size,
                                            ct.POINTER(ptr), ct.POINTER(size)]
    api.kpack_free_code_object.argtypes = [ptr]
    api.kpack_free_code_object.restype = None
    cache = ptr()
    rc = api.kpack_cache_create(ct.byref(cache))
    if rc:
        raise RuntimeError(f"kpack_cache_create returned {rc}")
    result = {}
    isa = (text * 1)(b"amdgcn-amd-amdhsa--gfx906")
    try:
        for path, rows in libraries.items():
            loaded, missing = [], []
            for metadata, index in rows:
                output, length = ptr(), size()
                rc = api.kpack_load_code_object(cache, metadata, os.fsencode(path), index, isa, 1,
                                                ct.byref(output), ct.byref(length))
                if rc:
                    missing.append({"index": index, "kpack_error": rc})
                    continue
                try:
                    header = ct.string_at(output, min(length.value, 64))
                    if (len(header) != 64 or header[:6] != b"\x7fELF\x02\x01" or
                            struct.unpack_from("<H", header, 18)[0] != 224 or
                            struct.unpack_from("<I", header, 48)[0] & 0xFF != 0x2F):
                        raise ValueError(f"{path.name} #{index}: unexpected AMDGPU ELF header")
                    loaded.append(index)
                finally:
                    api.kpack_free_code_object(output)
            result[path.relative_to(root).as_posix()] = {
                "registered": len(rows), "loaded_gfx906": loaded, "missing": missing}
    finally:
        api.kpack_cache_destroy(cache)
    # One host DLL registers bundles for multiple GPU families. Missing bundles
    # are useful diagnostics, but measuring API support requires an actual operation.
    return {"runtime": str(root), "provenance": str(provenance) if provenance else None,
            "archives": [p.name for p in packs], "libraries": result,
            "all_host_registrations_have_gfx906_objects": all(not entry["missing"] for entry in result.values())}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runtime", type=Path)
    parser.add_argument("--provenance", type=Path, help="Enforce the release input-provenance.json digests")
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--require-all-host-registrations", action="store_true",
                        help="Return 1 when any registration lacks a gfx906 object, even architecture-specific registrations")
    args = parser.parse_args()
    report = verify(args.runtime.resolve(), args.provenance)
    args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    for library, row in report["libraries"].items():
        print(f"{library}: {len(row['loaded_gfx906'])}/{row['registered']}")
    raise SystemExit(1 if args.require_all_host_registrations and not report["all_host_registrations_have_gfx906_objects"] else 0)
