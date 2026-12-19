"""Embed the two loadable ranges of a verified gfx906 arithmetic or staging kernel."""

import argparse
import hashlib
from pathlib import Path
import struct


# Descriptor VA, code VA, instruction length, SHA-256(descriptor || instructions).
KERNELS = {
    "check": (0x580, 0x1600, 128, "91939efa5d4331e9f62691731a1a1bb5e33194fa002260e8a49c428db2c0c607"),
    "copy": (0x540, 0x1600, 220, "970364fcc86830a1658e9725717b1d8fab9195ca95e2eadb7d39a8caef101f82"),
}


def file_range(image, address, size):
    table_offset, = struct.unpack_from("<Q", image, 32)
    entry_size, entry_count = struct.unpack_from("<HH", image, 54)
    if entry_size < 56 or table_offset + entry_count * entry_size > len(image):
        raise ValueError("Invalid ELF program header table")
    ranges = []
    for i in range(entry_count):
        kind, _, offset, va, _, file_size, _, _ = struct.unpack_from("<IIQQQQQQ", image, table_offset + i * entry_size)
        if kind == 1 and va <= address and address + size <= va + file_size:
            begin = offset + address - va
            if begin + size > len(image):
                raise ValueError("Truncated loadable segment")
            ranges.append(image[begin:begin + size])
    if len(ranges) != 1:
        raise ValueError(f"Expected one loadable range at {address:#x}")
    return ranges[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel", choices=KERNELS)
    parser.add_argument("code_object", type=Path)
    parser.add_argument("header", type=Path)
    args = parser.parse_args()
    image = args.code_object.read_bytes()
    if len(image) < 64 or image[:9] != b"\x7fELF\x02\x01\x01\x40\x02" or struct.unpack_from("<HH", image, 16) != (3, 224):
        raise ValueError("Expected a 64-bit little-endian AMDGPU HSA code object v4")
    if (int.from_bytes(image[48:52], "little") & 0xff) != 0x2f:
        raise ValueError("Expected gfx906")
    descriptor_va, code_va, code_size, expected = KERNELS[args.kernel]
    descriptor = file_range(image, descriptor_va, 64)
    code = file_range(image, code_va, code_size)
    if descriptor_va + int.from_bytes(descriptor[16:24], "little", signed=True) != code_va:
        raise ValueError("The kernel descriptor points to a different entry address")
    digest = hashlib.sha256(descriptor + code).hexdigest()
    if digest != expected:
        raise ValueError(f"{args.kernel} has an unexpected hash for its descriptor and instructions: {digest}, expected {expected}")
    template_name, variable = ("Pal57ProbeKernel.h.in", "kernel") if args.kernel == "check" else ("StagedCopy.h.in", "copy")
    header = Path(__file__).with_name(template_name).read_text(encoding="utf-8")
    header = header.replace("@copy_length@", str(len(code)))
    for name, block in (("descriptor", descriptor), ("code", code)):
        header = header.replace(f"@{variable}_{name}@", "".join(f"0x{byte:02x}," for byte in block))
    args.header.write_text(header, encoding="ascii")
    print(f"{args.kernel}: {len(descriptor)} descriptor bytes + {len(code)} instruction bytes, SHA-256 {digest}")


if __name__ == "__main__":
    main()
