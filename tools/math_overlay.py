"""Select the gfx906 math payload, not the SDK's generic gfx908 kernels."""
import base64
import csv
import hashlib
import io
from pathlib import Path, PurePosixPath
import shutil
import tempfile
import zipfile


def assemble(wheels, out, manifest):
    if out.exists():
        raise FileExistsError(out)
    entries = {}
    for row in manifest.read_text().splitlines():
        digest, name = row.split('  ', 1)
        rel = PurePosixPath(name)
        if rel.is_absolute() or '..' in rel.parts or '\\' in name or ':' in name or name in entries:
            raise ValueError(name)
        entries[name] = digest
    if len(entries) != 221:
        raise ValueError('Expected 7 shared objects, 210 rocBLAS files and 4 KPACKs')
    out.parent.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        stage = Path(tmp) / 'math'
        for wheel in wheels:
            with zipfile.ZipFile(wheel) as z:
                record, = [n for n in z.namelist() if n.endswith('.dist-info/RECORD')]
                rows = csv.reader(io.StringIO(z.read(record).decode('utf8')))
                records = {r[0]: r[1:] for r in rows}
                for member in z.infolist():
                    name = member.filename
                    prefix = '_rocm_sdk_libraries/'
                    if not name.startswith(prefix) or name[len(prefix):] not in entries:
                        continue
                    rel = name[len(prefix):]
                    dest = stage / rel
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    with z.open(member) as src, dest.open('xb') as dst:
                        shutil.copyfileobj(src, dst, 1024 * 1024)
                    with dest.open('rb') as stream:
                        h = hashlib.file_digest(stream, 'sha256')
                    encoded = base64.urlsafe_b64encode(h.digest()).decode().rstrip('=')
                    if records[name] != ['sha256=' + encoded, str(dest.stat().st_size)] or h.hexdigest() != entries[rel]:
                        raise ValueError(f'Math payload mismatch: {rel}')
        missing = [n for n in entries if not (stage / n).is_file()]
        if missing:
            raise ValueError(f'Missing {len(missing)} files: {missing[:4]}')
        stage.rename(out)
    print('Verified 221 AMD math files:', out)
