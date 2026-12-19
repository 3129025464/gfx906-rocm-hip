"""Extract the official SDK 10.2 gfx906 Tensile kernels for the Windows ROCm package."""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import struct
import subprocess
import tempfile
import zipfile

WHEEL_SHA = '75ca4a44fd4e4d8eaac67e2ff75f743f54a01391eedcea8e14dd95fa544c44e0'
ARCH_TARGET = 'hipv4-amdgcn-amd-amdhsa--gfx906'
HOST_TARGET = 'host-x86_64-unknown-linux-gnu-'
PREFIX = '_rocm_sdk_libraries/bin/rocblas/library/gfx906/'


def file_sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def extract(wheel, bundler, destination):
    if file_sha(wheel) != WHEEL_SHA:
        raise ValueError('Unexpected gfx906 device wheel digest')
    if destination.exists():
        raise FileExistsError(destination)
    records = []
    with tempfile.TemporaryDirectory(dir=destination.parent) as temp_dir, zipfile.ZipFile(wheel) as archive:
        scratch = Path(temp_dir)
        result = scratch / 'result'; result.mkdir()
        entries = [n for n in archive.namelist() if n.startswith(PREFIX) and n.endswith('.co')]
        if len(set(entries)) != 42 or len(entries) != 42:
            raise ValueError('Unexpected number of compressed Tensile kernels')
        for member in sorted(entries):
            name = PurePosixPath(member).name
            if member != PREFIX + name:
                raise ValueError(f'Unexpected path: {member}')
            original = archive.read(member)
            if original[:8] != b'CCOB\x03\x00\x01\x00':
                raise ValueError(f'Invalid compressed CCOB v3 header: {name}')
            source = scratch / 'input.co'; source.write_bytes(original)
            command = [str(bundler), '-type=o', f'-input={source}']
            targets = subprocess.check_output([*command, '-list'], text=True).splitlines()
            if sorted(targets) != sorted((ARCH_TARGET, HOST_TARGET)):
                raise ValueError(f'Unexpected members in {name}: {targets}')
            output = result / name
            host = scratch / 'host.o'
            subprocess.run(
                [*command, '-unbundle', f'-targets={ARCH_TARGET},{HOST_TARGET}',
                 f'-output={output}', f'-output={host}'],
                check=True,
            )
            data = output.read_bytes()
            if host.stat().st_size or len(data) < 64 or data[:8] != b'\x7fELF\x02\x01\x01\x40':
                raise ValueError(f'Invalid GPU or nonempty host object: {name}')
            flags = struct.unpack_from('<I', data, 48)[0]
            if data[8] not in (2,3,4) or struct.unpack_from('<HH', data,16) != (3,224) or flags & 0xff != 0x2f:
                raise ValueError(f'Unexpected ELF ABI or architecture: {name}')
            records.append(dict(name=name, source_sha256=hashlib.sha256(original).hexdigest(), source_bytes=len(original),
                                sha256=hashlib.sha256(data).hexdigest(), bytes=len(data), version=data[8]+2, flags=hex(flags)))
        manifest = dict(wheel=wheel.name, wheel_sha256=WHEEL_SHA, bundler_sha256=file_sha(bundler), target=ARCH_TARGET, files=records)
        (result/'objects.json').write_text(json.dumps(manifest,indent=2)+'\n',encoding='utf-8')
        result.rename(destination)
    return manifest


if __name__ == '__main__':
    cli=argparse.ArgumentParser(description=__doc__)
    for option in ('wheel','bundler','output'):
        cli.add_argument('--'+option,type=Path,required=True)
    options=cli.parse_args()
    items=extract(options.wheel.resolve(), options.bundler.resolve(), options.output.resolve())['files']
    print(f'{len(items)} kernels, code object versions {sorted({i["version"] for i in items})}')
