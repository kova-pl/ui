"""Audit the public desktop model and run a downstream app outside the checkout."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CONTRACT = Path('contracts/desktop-sdk-v1.json')
SAMPLE = ROOT / 'examples/desktop_sdk/main.kova'
IMPORT = re.compile(r'\bimport\s+([\w.]+?)(?:\.\{([^}]*)\}|(?=\s|$))', re.S)


def imports(text):
    clean = re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"', ' ', text, flags=re.S)
    return [(pkg, {item.strip().split()[0] for item in names.split(',') if item.strip()})
            for pkg, names in IMPORT.findall(clean)]


def public_only(text, packages):
    for pkg, symbols in imports(text):
        if pkg.startswith('std.'):
            continue
        if pkg not in packages or not symbols or symbols - set(packages[pkg]):
            raise ValueError(f'non-public consumer import {pkg} {sorted(symbols)}')
    if re.search(r'\b(?:extern|kova_gpu_\w+|kova_pal_\w+|kova_ui_host_\w+)\b', text):
        raise ValueError('consumer used a private ABI')


def no_reverse(text):
    for name, _ in imports(text):
        if name == 'x.terminal' or name.startswith('x.terminal.'):
            raise ValueError(f'reverse dependency {name}')


def audit():
    metadata = json.loads((ROOT / CONTRACT).read_bytes())
    assert metadata['id'] == 'kova.ui.desktop.v1' and metadata['host_abi'] == 1
    header = ROOT / 'include/kova/ffi/kova_ui_host_abi.h'
    assert hashlib.sha256(header.read_bytes()).hexdigest() == metadata['host_header_sha256']
    for tree in ['x', 'cmd']:
        for file in (ROOT / tree).rglob('*.kova'):
            try:
                no_reverse(file.read_text(encoding='utf8'))
            except ValueError as e:
                raise ValueError(f'{file}: {e}') from e
    packages = metadata['packages']
    public_only(SAMPLE.read_text(encoding='utf8'), packages)
    for bad in ['import x.infra.render.{RectF}', 'import x.ui.{Secret as Alias}',
                'import x.pal.sys', 'extern "c" fn kova_gpu_hidden()',
                'import x.terminal.core.{Provider}']:
        try:
            if 'terminal' in bad:
                no_reverse(bad)
            else:
                public_only(bad, packages)
        except ValueError:
            continue
        raise AssertionError(f'negative test unexpectedly accepted {bad}')
    mod = (ROOT / 'mod.kova').read_text(encoding='utf8')
    entries = re.findall(r'sdk.depend_on\(b.add_install_file\(b.path\("([^"]+)"\), "desktop-sdk/([^"]+)"', mod)
    assert entries and all(a == b for a, b in entries)
    paths = {Path(name) for name, _ in entries}
    assert CONTRACT in paths and len(paths) == len(entries)
    definitions = {}
    for name in paths:
        assert (ROOT / name).is_file(), name
        if name.suffix != '.kova':
            continue
        source = (ROOT / name).read_text(encoding='utf8')
        pkg = re.search(r'^package (\S+)', source, re.M)[1]
        definitions.setdefault(pkg, set()).update(
            re.findall(r'^pub (?:struct|enum|fn|type) (\w+)', source, re.M))
        for dep, _ in imports(source):
            if dep.startswith('std.'):
                continue
            prefix = Path(*dep.split('.')) if '.' in dep else name.parent / dep
            assert prefix.with_suffix('.kova') in paths or prefix / (prefix.name + '.kova') in paths, (name,dep)
    for pkg, names in packages.items():
        assert not set(names) - definitions[pkg], (pkg, set(names) - definitions[pkg])
    return paths


def run(directory, paths, compiler):
    actual = {p.relative_to(directory) for p in directory.rglob('*') if p.is_file()}
    assert actual == paths, actual ^ paths
    for name in paths:
        assert (directory / name).read_bytes() == (ROOT / name).read_bytes(), name
    assert not any(p.is_symlink() for p in directory.rglob('*'))
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / 'downstream'
        shutil.copytree(directory, root)
        shutil.copyfile(SAMPLE, root / 'main.kova')
        result = subprocess.run([compiler, 'run', 'main.kova'], cwd=root, check=True,
                                stdout=subprocess.PIPE, text=True, timeout=180)
        assert 'desktop-sdk.v1 model passed' in result.stdout, result.stdout
        print(result.stdout)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--installed', type=Path)
    parser.add_argument('--compiler', default='kova')
    args = parser.parse_args()
    paths = audit()
    print(f'ABI, SDK import policy and {len(paths)} install entries verified')
    if args.installed:
        run(args.installed, paths, args.compiler)
