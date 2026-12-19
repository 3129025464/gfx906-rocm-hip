#!/usr/bin/env python3
"""Recreate the pinned port from checked release sources, never from HEAD."""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import tarfile
import tempfile
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
LOCKS = ROOT / 'runtime/provenance'
SOURCE = ROOT / 'runtime/port/src'


def lock(name):
    return json.loads((LOCKS / (name + '.json')).read_text(encoding='utf8'))


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def fetch(spec, cache, offline):
    name = spec.get('archive') or spec['filename']
    path = cache / name
    if not path.exists():
        if offline:
            raise FileNotFoundError(path)
        url = spec.get('archive_url') or spec['url']
        if not url.startswith('https://'):
            raise ValueError(url)
        cache.mkdir(parents=True, exist_ok=True)
        print('Downloading', name, flush=True)
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            part = Path(tmp) / name
            with urlopen(url, timeout=120) as src, part.open('xb') as out:
                shutil.copyfileobj(src, out, 1024 * 1024)
            if digest(part) != spec['sha256']:
                raise ValueError(f'Unrecognized download: {name}')
            part.rename(path)
    elif not path.is_file() or digest(path) != spec['sha256']:
        raise ValueError(f'Wrong cached file: {path}')
    print('SHA256 OK', name, flush=True)
    return path


def unpack(archive, prefix, dest):
    # Only regular files from the expected subdirectory. Never materialize symlinks.
    with tarfile.open(archive, 'r:gz') as tar:
        for member in tar:
            if member.isdir():
                continue
            rel = PurePosixPath(member.name).relative_to(prefix)
            if '..' in rel.parts or ':' in member.name or '\\' in member.name or not rel.parts:
                raise ValueError(member.name)
            if prefix == 'zstd-1.5.7' and rel.parts[:3] == ('tests', 'cli-tests', 'bin'):
                continue  # Upstream test wrappers; not part of the Windows build.
            if not member.isfile():
                raise ValueError(member.name)
            destfile = dest / rel
            destfile.parent.mkdir(parents=True, exist_ok=True)
            with tar.extractfile(member) as src, destfile.open('xb') as out:
                shutil.copyfileobj(src, out)
            if member.mode & 0o111:
                destfile.chmod(0o755)


def verify(tree):
    platform = 'windows' if (tree / 'shared/amdgpu-windows-interop').is_dir() else 'linux'
    expected = lock('patched-trees')[platform]
    names = sorted(p.relative_to(tree).as_posix() for p in tree.rglob('*') if p.is_file())
    result = hashlib.sha256()
    for name in names:
        result.update(f'{digest(tree / name)}  {name}\n'.encode())
    if {'files': len(names), 'sha256': result.hexdigest()} != expected:
        raise ValueError(f'Unexpected source tree: {len(names)} files, {result.hexdigest()}')
    print(f'{platform} source verified: {len(names)} files, {result.hexdigest()}')


def configure_interop(tree):
    # Local Windows input only. Scope C++11 to oclelf rather than overriding MSVC flags.
    path = tree / 'shared/amdgpu-windows-interop/hsail-compiler/lib/loaders/elf/utils/libelf/CMakeLists.txt'
    if digest(path) != '93d918a74b6cbbcb00edebb601d632a5b6ddbe2af3676e038344f3a15cd158b9':
        raise ValueError('Unexpected interop revision')
    lines = path.read_bytes().splitlines(keepends=True)
    lines[27:27] = [b'target_compile_features(oclelf PRIVATE cxx_std_11)\n']
    del lines[8:10]
    path.write_bytes(b''.join(lines))


def patch(tree):
    # Only the parent AMD source tree is the patch root, not the user's Git checkout.
    env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
    env['GIT_CEILING_DIRECTORIES'] = str(tree.parent.resolve())
    for file in sorted((ROOT / 'patches').glob('*.patch')):
        print('Applying', file.name, flush=True)
        subprocess.run(['git', '-c', 'core.autocrlf=false', 'apply', '--no-index',
                        '--whitespace=nowarn', str(file)], cwd=tree, env=env, check=True)
    shutil.copytree(ROOT / 'overlay', tree, dirs_exist_ok=True)


def sources(args):
    out = args.out.resolve() if args.out else SOURCE
    if out.exists():
        raise FileExistsError(f'{out} exists; use verify or choose a new --out')
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as td:
        tree = Path(td) / 'src'
        for part in lock('source-lock')['components']:
            if part['path'] == 'shared/amdgpu-windows-interop':
                if not args.interop:
                    continue
                archive = args.interop
                if digest(archive) != part['sha256']:
                    raise ValueError('Unexpected AMD Windows interop archive')
            else:
                archive = fetch(part, args.cache, args.offline)
            unpack(archive, Path(part['path']).name, tree / part['path'])
        if args.interop:
            configure_interop(tree)
        patch(tree)
        verify(tree)
        tree.rename(out)


def windows(args):
    from windows_sdk import unpack as extract_sdk
    spec = lock('windows-inputs')
    sdk = args.action == 'windows-sdk'
    out = args.out.resolve() if args.out else ROOT / ('sdk' if sdk else 'vendor')
    if out.exists():
        raise FileExistsError(out)
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as td:
        stage = Path(td) / 'staging'
        stage.mkdir()
        if sdk:
            inputs = {k: {'path': fetch(spec['sdk'][k], args.cache, args.offline)}
                      for k in ('core', 'libraries', 'devel')}
            extract_sdk(inputs, stage)
        else:
            for name, item in spec['vendor'].items():
                path = fetch(item, args.cache, args.offline)
                if 'prefix' in item:
                    unpack(path, item['prefix'], stage / name)
                else:
                    shutil.copyfile(path, stage / name)
        stage.rename(out)
    print('Prepared', out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('action', choices=['sources', 'verify', 'linux-sdk', 'linux-math',
                                          'windows-deps', 'windows-sdk', 'windows-device'])
    parser.add_argument('--cache', type=Path, default=ROOT / 'cache')
    parser.add_argument('--offline', action='store_true')
    parser.add_argument('--out', type=Path, help='New output directory, or tree to verify')
    parser.add_argument('--interop', type=Path, help='Locally provided AMD Windows interop archive')
    args = parser.parse_args()
    if args.action == 'sources':
        sources(args)
    elif args.action == 'verify':
        verify(args.out or SOURCE)
    elif args.action == 'windows-device':
        fetch(lock('windows-inputs')['sdk']['device'], args.cache, args.offline)
    elif args.action.startswith('windows-'):
        windows(args)
    elif args.action == 'linux-sdk':
        print(fetch(lock('linux-inputs')['sdk'], args.cache, args.offline))
    else:
        import math_overlay
        wheels = [fetch(lock('linux-inputs')[name], args.cache, args.offline)
                  for name in ('libraries', 'device-gfx906')]
        math_overlay.assemble(wheels, args.out or ROOT / 'build/math', ROOT / 'linux/math-files.sha256')


if __name__ == '__main__':
    main()
