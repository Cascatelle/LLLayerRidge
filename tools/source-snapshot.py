import argparse
import hashlib
import json
from datetime import datetime, timezone
from pathlib import Path
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile


def sources(root):
    out = {}
    excluded = {'.git', '.xmake', '.codegraph', 'bin', 'build', 'backups', '__pycache__'}
    for folder, dirs, files in __import__('os').walk(root):
        base = Path(folder)
        dirs[:] = sorted(d for d in dirs if d not in excluded and not (base / d).is_symlink()
                         and not (base / d).is_junction())
        for name in sorted(files):
            p = base / name
            if not p.is_symlink():
                out[p.relative_to(root).as_posix()] = p.read_bytes()
    return out


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument('--root', type=Path, default=Path.cwd())
    cli.add_argument('--label', required=True)
    cli.add_argument('--target', help='Run xmake build after verification')
    a = cli.parse_args()
    if not __import__('re').fullmatch(r'[a-zA-Z0-9_.-]+', a.label):
        cli.error('Invalid label')
    root = a.root.resolve()
    if not (root / 'xmake.lua').is_file():
        cli.error('Expected project root')
    store = root.parent / 'source-backups'
    store.mkdir(exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    path = store / f'{a.label}-{stamp}.zip'
    data = sources(root)
    if 'SOURCE-SNAPSHOT.json' in data:
        cli.error('Reserved snapshot metadata name')
    hashes = {k: hashlib.sha256(v).hexdigest() for k, v in data.items()}
    command = ['xmake', 'build', a.target] if a.target else None
    meta = dict(root=str(root), time_utc=stamp, command=command, files=hashes)
    with ZipFile(path, 'x', ZIP_DEFLATED) as z:
        for k, v in data.items():
            z.writestr(k, v)
        z.writestr('SOURCE-SNAPSHOT.json', json.dumps(meta, indent=2))
    with ZipFile(path) as z:
        assert z.testzip() is None
        assert all(hashlib.sha256(z.read(k)).hexdigest() == h for k,h in hashes.items())
    print(f'Verified {len(data)} files: {path}', flush=True)
    if command:
        result = subprocess.run(command, cwd=root).returncode
        unchanged = sources(root) == data
        path.with_suffix('.build.json').write_text(json.dumps(dict(exit_code=result, sources_unchanged=unchanged), indent=2))
        if not unchanged:
            raise SystemExit('Sources changed during build; do not release this binary')
        raise SystemExit(result)


if __name__ == '__main__':
    main()
