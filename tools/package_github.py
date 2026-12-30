"""Assemble a clean source tree for GitHub from the working checkout.

Keeps build inputs only: no build output, packages, QA evidence, local snapshots, vendored
code the build no longer references, or internal documentation. Links to removed
documentation are stripped from the published READMEs.
"""
from __future__ import annotations

import argparse
import hashlib
import re
import shutil
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INCLUDE = ['src', 'tests', 'resources', 'apps', 'tools', 'third_party', 'xmake.lua', 'manifest.json', 'tooth.json', 'README.md', 'README.zh-CN.md', 'LICENSE', '.gitignore']
EXCLUDE_TOOLS = {'deploy_to_instance.ps1', 'check_comparison_sdr.py'}
EXCLUDE_ANY = {'__pycache__', '.pytest_cache', 'Thumbs.db', '.DS_Store'}

# Internal README fragments can already be absent in a published source tree.
README_DROPS = [
    '[2.0 架构与分工](docs/V2_ARCHITECTURE.md) · [维护与版本适配](docs/MAINTENANCE.md) · '
    '[1.x 版本记录与画面对照](docs/1.x-history.md)\n\n',
    '光影包作者可参考[远景纹理接口](docs/ARKE_SHADERPACK.md)。',
    '[捕获手册](docs/M0_CAPTURE_RUNBOOK.md)',
    '\n[粗网格缓存、流送计时与验收](docs/LOD_STREAMING.md) · [远景渲染路线](docs/LOD_RENDERING_DIRECTION.md)\n',
]


def keep(path: Path, relative: Path) -> bool:
    if any(part in EXCLUDE_ANY for part in relative.parts):
        return False
    if relative.parts and relative.parts[0] == 'tools' and relative.name in EXCLUDE_TOOLS:
        return False
    return path.suffix not in {'.pyc', '.pdb', '.ilk', '.zip'}


def clean_readme(text: str) -> str:
    for fragment in README_DROPS:
        if text.count(fragment) > 1:
            raise SystemExit(f'README fragment appears more than once: {fragment!r}')
        text = text.replace(fragment, '')
    if re.search(r'\]\(docs/', text):
        raise SystemExit('README still links to removed documentation')
    return text


def _force_remove(function, path, exc):
    # Windows keeps .git objects read-only; clear the flag and retry once.
    import os
    import stat
    os.chmod(path, stat.S_IWRITE)
    function(path)


def build(output: Path, overwrite: bool):
    if output.exists():
        if not overwrite:
            raise SystemExit(f'{output} exists; pass --overwrite to replace it')
        shutil.rmtree(output, onexc=_force_remove)
    stage = output / 'LLLayerRidge'
    for name in INCLUDE:
        source = ROOT / name
        if not source.exists():
            if name == 'LICENSE':
                continue
            raise SystemExit(f'missing required entry: {name}')
        if source.is_file():
            stage.mkdir(parents=True, exist_ok=True)
            if name in {'README.md', 'README.zh-CN.md'}:
                (stage / name).write_text(clean_readme(source.read_text(encoding='utf-8')), encoding='utf-8')
            else:
                shutil.copy2(source, stage / name)
            continue
        for path in sorted(source.rglob('*')):
            relative = path.relative_to(ROOT)
            if not path.is_file() or not keep(path, relative):
                continue
            target = stage / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, target)
    files = sorted(p for p in stage.rglob('*') if p.is_file())
    archive = output / 'LLLayerRidge-source.zip'
    with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED) as z:
        for path in files:
            z.write(path, path.relative_to(output).as_posix())
    with zipfile.ZipFile(archive) as z:
        if z.testzip() is not None:
            raise SystemExit('archive failed its own integrity check')
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    total = sum(p.stat().st_size for p in files)
    print(f'{len(files)} files, {total / 1024 / 1024:.2f} MiB staged')
    print(f'{archive} sha256={digest}')
    missing = [n for n in INCLUDE if not (stage / n).exists()]
    if missing:
        print('absent (optional):', ', '.join(missing))


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('output', type=Path)
    ap.add_argument('--overwrite', action='store_true')
    args = ap.parse_args()
    build(args.output, args.overwrite)
