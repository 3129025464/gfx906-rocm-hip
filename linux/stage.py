#!/usr/bin/env python3
"""Build a fresh Docker context only from the declared release inputs."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / 'build'
SDK = Path(os.environ.get('ROCM_PATH', '/opt/rocm')).resolve()
KIT = BUILD / 'hip/replacement-kit'
MATH = BUILD / 'math'


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def copy(src, target, expected=None, executable=False):
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists():
        raise FileExistsError(target)
    shutil.copyfile(src, target)
    if expected is not None and sha(target) != expected:
        raise ValueError(f'Unexpected release input: {src}')
    target.chmod(0o755 if executable else 0o644)


def entries(name):
    for row in (ROOT / 'linux' / name).read_text().splitlines():
        value, path = row.split('  ', 1)
        if Path(path).is_absolute() or '..' in Path(path).parts:
            raise ValueError(path)
        yield value, Path(path)


def stage(ctx):
    prefix = ctx / 'prefix'
    lib = prefix / 'lib'
    manifest = json.loads((KIT / 'replacement-manifest.json').read_text())
    for name in ['libamdhip64.so.7', 'libhiprtc.so.7', 'libhiprtc-builtins.so.7']:
        copy(KIT / 'lib' / name, lib / name, manifest['files'][name]['sha256'])
    for digest, file in entries('math-files.sha256'):
        copy(MATH / file, prefix / file, digest)
    for digest, file in entries('sdk-libs.sha256'):
        for directory in ['lib', 'lib/rocm_sysdeps/lib', 'lib/llvm/lib', 'lib/llvm/lib/x86_64-unknown-linux-gnu']:
            src = SDK / directory / file.name
            if src.is_file() and sha(src) == digest:
                copy(src, prefix / file, digest)
                break
        else:
            raise ValueError(f'No matching SDK dependency: {file.name}')
    for path in sorted(lib.glob('*.so.*')):
        (lib / (path.name.split('.so.')[0] + '.so')).symlink_to(path.name)
    for directory in ('lib/llvm/amdgcn/bitcode', 'share/doc'):
        shutil.copytree(SDK / directory, prefix / directory)
    doc = prefix / 'share/doc/gfx906-rocm-hip'
    shutil.copytree(ROOT / 'licenses', doc / 'licenses')
    for name in ['LICENSE', 'NOTICE']:
        copy(ROOT / name, doc / name)
    for name in ['runtime-probe', 'math-probe', 'gemmex', 'staged-transfer', 'linux-peer']:
        copy(BUILD / 'probes' / name, prefix / 'validation' / name, executable=True)
    copy(ROOT / 'linux/accept.sh', prefix / 'validation/accept.sh', executable=True)
    copy(ROOT / 'linux/Dockerfile', ctx / 'Dockerfile')
    # Make sure every dependency can be resolved without the development SDK on LD_LIBRARY_PATH.
    env = {'LD_LIBRARY_PATH': str(lib), 'PATH': '/usr/bin:/bin', 'LC_ALL': 'C'}
    for binary in [*lib.glob('*.so*'), *(prefix / 'validation').glob('*')]:
        if binary.is_symlink() or binary.suffix == '.sh':
            continue
        report = subprocess.check_output(['ldd', str(binary)], text=True, env=env)
        if 'not found' in report or str(SDK) + '/' in report:
            raise ValueError(f'Unresolved or external SDK dependency: {binary}\n{report}')
    # copytree preserves the builder's checkout modes (often 0700/0600).
    # OCI COPY changes ownership to root, but the container runs as UID 1000.
    for entry in prefix.rglob('*'):
        if not entry.is_symlink():
            entry.chmod(0o755 if entry.is_dir() or entry.parent == prefix / 'validation' else 0o644)
    with (prefix / 'SHA256SUMS').open('x') as output:
        for path in sorted(prefix.rglob('*')):
            if path.is_file() and not path.is_symlink() and path.name != 'SHA256SUMS':
                print(sha(path), ' ' + str(path.relative_to(prefix)), file=output)


if __name__ == '__main__':
    os.umask(0o022)
    out = ROOT / 'context'
    if out.exists():
        raise FileExistsError('Choose a clean checkout or move the existing context first')
    with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
        ctx = Path(tmp) / 'context'
        stage(ctx)
        ctx.rename(out)
    print('Docker build context:', out)
