"""Audit the public desktop model and run downstream apps outside the checkout."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CONTRACT = Path('contracts/desktop-sdk-v1.json')
SAMPLE = ROOT / 'examples/desktop_sdk/main.kova'
PAINT_SAMPLE = ROOT / 'examples/desktop_sdk/paint_consumer.kova'
WAVE_A_SAMPLE = ROOT / 'tests/pure_kova/test_rich_surfaces_wave_a.kova'
WAVE_B_SAMPLE = ROOT / 'tests/pure_kova/test_paragraph_shaper_and_rich_doc.kova'
VP_SESSION_SAMPLE = ROOT / 'tests/pure_kova/test_viewport_session_lifecycle.kova'
TEXT_MAPPING_SAMPLE = ROOT / 'tests/pure_kova/test_fulltext_ax_and_text_mapping.kova'
SNAPSHOT_SIGNAL_SAMPLE = ROOT / 'tests/pure_kova/test_snapshot_signal.kova'
DRAWN_COMPONENT_SAMPLE = ROOT / 'tests/pure_kova/test_drawn_component_lifecycle.kova'
RETAINED_RECORDING_SAMPLE = ROOT / 'tests/pure_kova/test_retained_recording_and_paintslot_gen.kova'
SCROLL_DOMAIN_SAMPLE = ROOT / 'tests/pure_kova/test_independent_scroll_domain_damage.kova'
INCREMENTAL_ORACLE_SAMPLE = ROOT / 'tests/pure_kova/test_incremental_render_oracle.kova'
NOTEBOOK_DUAL_ENGINE_SAMPLE = ROOT / 'examples/desktop_sdk/notebook_dual_engine_consumer.kova'
UI_KIT_TOKENS_SAMPLE = ROOT / 'tests/pure_kova/test_ui_kit_tokens_and_primitives.kova'
UI_KIT_COMPOSITES_SAMPLE = ROOT / 'tests/pure_kova/test_ui_kit_composites.kova'
UI_KIT_DIAGNOSTICS_SAMPLE = ROOT / 'tests/pure_kova/test_aesthetic_diagnostics_w1301_w1306.kova'
UI_KIT_OVERLAY_SAMPLE = ROOT / 'tests/pure_kova/test_violation_overlay_and_provenance.kova'
UI_KIT_ELEMENTS_SAMPLE = ROOT / 'tests/pure_kova/test_ui_kit_elements_and_theme.kova'
UI_KIT_FORMS_SAMPLE = ROOT / 'tests/pure_kova/test_ui_kit_forms.kova'
UI_KIT_OVERLAYS_NAV_SAMPLE = ROOT / 'tests/pure_kova/test_ui_kit_overlays_and_nav.kova'
NOTEBOOK_DUAL_ENGINE_CORE_SAMPLE = ROOT / 'tests/pure_kova/test_notebook_dual_engine_core.kova'
UI_KIT_FULL_SHOWCASE_SAMPLE = ROOT / 'tests/pure_kova/test_ui_kit_full_showcase.kova'
NOTEBOOK_WORKBENCH_SAMPLE = ROOT / 'tests/pure_kova/test_notebook_workbench_and_oracle.kova'
NOTEBOOK_WORKBENCH_APP_SAMPLE = ROOT / 'examples/notebook_workbench/main.kova'
IMPORT = re.compile(r'\bimport\s+([\w.]+?)(?:\.\{([^}]*)\}|(?=\s|$))', re.S)
FORBIDDEN_SDK_DOMAIN = re.compile(r'\b(?:VtParser|SshSession|PtyHandle|TerminalPane)\b')
REQUIRED_FAMILIES = {'App/Window', 'KeyEvent/TextInput', 'Surface', 'Font', 'Transfer', 'VirtualAX'}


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
    assert set(metadata.get('families', ())) == REQUIRED_FAMILIES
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
    public_only(PAINT_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(WAVE_A_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(WAVE_B_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(VP_SESSION_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(TEXT_MAPPING_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(SNAPSHOT_SIGNAL_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(DRAWN_COMPONENT_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(RETAINED_RECORDING_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(SCROLL_DOMAIN_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(INCREMENTAL_ORACLE_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(NOTEBOOK_DUAL_ENGINE_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(UI_KIT_TOKENS_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(UI_KIT_COMPOSITES_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(UI_KIT_DIAGNOSTICS_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(UI_KIT_OVERLAY_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(UI_KIT_ELEMENTS_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(UI_KIT_FORMS_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(UI_KIT_OVERLAYS_NAV_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(NOTEBOOK_DUAL_ENGINE_CORE_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(UI_KIT_FULL_SHOWCASE_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(NOTEBOOK_WORKBENCH_SAMPLE.read_text(encoding='utf8'), packages)
    public_only(NOTEBOOK_WORKBENCH_APP_SAMPLE.read_text(encoding='utf8'), packages)
    for bad in ['import x.infra.render.{RectF}', 'import x.ui.{Secret as Alias}',
                'import x.pal.sys', 'extern "c" fn kova_gpu_hidden()',
                'extern "C" fn kova_ui_host_create()',
                'import x.infra.render.display_list.{DisplayList}',
                'import x.ui.store.graph_identity.{StoreGraphIdentity}',
                'import x.dev.cdp_handlers.{CdpHandlerSuite}',
                'import x.tooling.sim.{run_kova_ui_sim_cli}',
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
        assert not FORBIDDEN_SDK_DOMAIN.search(source), f'terminal domain leak in {name}'
        pkg = re.search(r'^package (\S+)', source, re.M)[1]
        definitions.setdefault(pkg, set()).update(
            re.findall(r'^pub (?:struct|enum|fn|type|const|trait) (\w+)', source, re.M))
        for dep, _ in imports(source):
            if dep.startswith('std.'):
                continue
            prefix = Path(*dep.split('.')) if '.' in dep else name.parent / dep
            assert prefix.with_suffix('.kova') in paths or prefix / (prefix.name + '.kova') in paths, (name, dep)
    for pkg, names in packages.items():
        assert not set(names) - definitions[pkg], (pkg, set(names) - definitions[pkg])
    return paths


def _run_one_consumer(compiler, directory, sample_path, target_name, expected_marker):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / 'downstream'
        shutil.copytree(directory, root)
        shutil.copyfile(sample_path, root / target_name)
        res = subprocess.run([compiler, 'run', target_name], cwd=root, check=True,
                             stdout=subprocess.PIPE, text=True, timeout=180)
        assert expected_marker in res.stdout, res.stdout
        print(res.stdout.strip())


def run(directory, paths, compiler):
    actual = {p.relative_to(directory) for p in directory.rglob('*') if p.is_file()}
    assert actual == paths, actual ^ paths
    for name in paths:
        assert (directory / name).read_bytes() == (ROOT / name).read_bytes(), name
    assert not any(p.is_symlink() for p in directory.rglob('*'))
    _run_one_consumer(compiler, directory, SAMPLE, 'main.kova', 'desktop-sdk.v1 model passed')
    _run_one_consumer(compiler, directory, PAINT_SAMPLE, 'paint_consumer.kova', 'desktop-sdk.v1.2 paint consumer passed')
    _run_one_consumer(compiler, directory, WAVE_A_SAMPLE, 'wave_a.kova', 'rich_surfaces_wave_a PASS')
    _run_one_consumer(compiler, directory, WAVE_B_SAMPLE, 'wave_b.kova', 'rich_surfaces_wave_b PASS')
    _run_one_consumer(compiler, directory, VP_SESSION_SAMPLE, 'vp_session.kova', 'viewport_session_lifecycle PASS')
    _run_one_consumer(compiler, directory, TEXT_MAPPING_SAMPLE, 'text_mapping_consumer.kova', 'fulltext_ax_and_text_mapping PASS')
    _run_one_consumer(compiler, directory, SNAPSHOT_SIGNAL_SAMPLE, 'snapshot_signal_consumer.kova', 'snapshot_signal PASS (KOV-1682)')
    _run_one_consumer(compiler, directory, DRAWN_COMPONENT_SAMPLE, 'drawn_component_consumer.kova', 'drawn_component_lifecycle PASS (KOV-1683)')
    _run_one_consumer(compiler, directory, RETAINED_RECORDING_SAMPLE, 'retained_recording_consumer.kova', 'retained_recording_and_paintslot_gen PASS (KOV-1684)')
    _run_one_consumer(compiler, directory, SCROLL_DOMAIN_SAMPLE, 'scroll_domain_consumer.kova', 'independent_scroll_domain_damage PASS (KOV-1685)')
    _run_one_consumer(compiler, directory, INCREMENTAL_ORACLE_SAMPLE, 'incremental_oracle_consumer.kova', 'incremental_render_oracle PASS (KOV-1688)')
    _run_one_consumer(compiler, directory, NOTEBOOK_DUAL_ENGINE_SAMPLE, 'notebook_dual_engine_consumer.kova', 'notebook_dual_engine_sdk_consumer PASS (KOV-1689)')
    _run_one_consumer(compiler, directory, UI_KIT_TOKENS_SAMPLE, 'ui_kit_tokens_consumer.kova', 'ui_kit_tokens_and_primitives PASS (KOV-1659)')
    _run_one_consumer(compiler, directory, UI_KIT_COMPOSITES_SAMPLE, 'ui_kit_composites_consumer.kova', 'ui_kit_composites PASS (KOV-1662)')
    _run_one_consumer(compiler, directory, UI_KIT_DIAGNOSTICS_SAMPLE, 'ui_kit_diagnostics_consumer.kova', 'aesthetic_diagnostics_w1301_w1306 PASS (KOV-1660)')
    _run_one_consumer(compiler, directory, UI_KIT_OVERLAY_SAMPLE, 'ui_kit_overlay_consumer.kova', 'violation_overlay_and_provenance PASS (KOV-1661)')
    _run_one_consumer(compiler, directory, UI_KIT_ELEMENTS_SAMPLE, 'ui_kit_elements_consumer.kova', 'ui_kit_elements_and_theme PASS (KOV-1707)')
    _run_one_consumer(compiler, directory, UI_KIT_FORMS_SAMPLE, 'ui_kit_forms_consumer.kova', 'ui_kit_forms PASS (KOV-1708)')
    _run_one_consumer(compiler, directory, UI_KIT_OVERLAYS_NAV_SAMPLE, 'ui_kit_overlays_nav_consumer.kova', 'ui_kit_overlays_and_nav PASS (KOV-1709)')
    _run_one_consumer(compiler, directory, NOTEBOOK_DUAL_ENGINE_CORE_SAMPLE, 'notebook_dual_engine_core_consumer.kova', 'notebook_dual_engine_core PASS (NOTE-6/NOTE-8)')
    _run_one_consumer(compiler, directory, UI_KIT_FULL_SHOWCASE_SAMPLE, 'ui_kit_full_showcase_consumer.kova', 'ui_kit_full_showcase PASS (KOV-1710)')
    _run_one_consumer(compiler, directory, NOTEBOOK_WORKBENCH_SAMPLE, 'notebook_workbench_consumer.kova', 'notebook_workbench_and_oracle PASS (NOTE-11/NOTE-12)')
    _run_one_consumer(compiler, directory, NOTEBOOK_WORKBENCH_APP_SAMPLE, 'notebook_workbench_app.kova', 'notebook_workbench_app PASS')


def run_cmake_consumer(cmake_build_dir, kova_sdk_dir):
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)
        prefix = base / 'prefix'
        consumer = base / 'consumer'
        out = base / 'build'
        subprocess.run(['cmake', '--install', str(cmake_build_dir), '--component', 'DesktopSDK',
                        '--prefix', str(prefix)], check=True, timeout=120)
        installed_headers = {p.relative_to(prefix).as_posix() for p in (prefix / 'include').rglob('*') if p.is_file()}
        assert installed_headers == {'include/kova/ffi/kova_ui_host_abi.h'}, installed_headers
        shutil.copytree(ROOT / 'examples/desktop_sdk', consumer)
        env = dict(os.environ)
        if kova_sdk_dir:
            env['KOVA_SDK_DIR'] = str(kova_sdk_dir)
        subprocess.run(['cmake', '-S', str(consumer), '-B', str(out),
                        f'-DCMAKE_PREFIX_PATH={prefix}'], env=env, check=True, timeout=120)
        subprocess.run(['cmake', '--build', str(out)], env=env, check=True, timeout=120)
        subprocess.run(['ctest', '--test-dir', str(out), '--output-on-failure'], env=env, check=True, timeout=60)
        print('CMake DesktopSDK install and out-of-tree native link verified')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--installed', type=Path)
    parser.add_argument('--compiler', default=os.environ.get('KOVA_BIN', 'kova'))
    parser.add_argument('--cmake-build', type=Path)
    parser.add_argument('--kova-sdk-dir', type=Path, default=os.environ.get('KOVA_SDK_DIR'))
    args = parser.parse_args()
    paths = audit()
    print(f'ABI, SDK import policy and {len(paths)} install entries verified')
    if args.installed:
        run(args.installed, paths, args.compiler)
    if args.cmake_build:
        run_cmake_consumer(args.cmake_build, args.kova_sdk_dir)
