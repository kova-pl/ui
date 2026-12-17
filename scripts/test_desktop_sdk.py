"""Audit the public desktop & headless App SDK models and run downstream apps outside the checkout."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CONTRACT = Path('contracts/desktop-sdk-v1.json')
INBOX = Path('cmd/inbox/main.kova')
FILTER = Path('tests/pure_kova/test_public_filter.kova')
BUSINESS_MAIN = Path('examples/business_desktop/main.kova')
BUSINESS_ACTIVITY = Path('examples/business_desktop/activity.kova')
SAMPLE = ROOT / 'examples/desktop_sdk/main.kova'
HEADLESS_APP_SDK_SAMPLE = ROOT / 'examples/desktop_sdk/headless_app_sdk_consumer.kova'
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
UI_KIT_FULL_SHOWCASE_SAMPLE = ROOT / 'tests/pure_kova/test_ui_kit_full_showcase.kova'
IMPORT = re.compile(r'\bimport\s+([\w.]+?)(?:\.\{([^}]*)\}|(?=\s|$))', re.S)
FORBIDDEN_SDK_DOMAIN = re.compile(r'\b(?:VtParser|SshSession|PtyHandle|TerminalPane)\b')
FORBIDDEN_DBX_DOMAIN = re.compile(r'\b(?:Dbx\w*|SqlEngine|QueryPlan|CatalogTable)\b')
FORBIDDEN_HEADLESS_DEP_PREFIXES = ('x.ui', 'x.infra', 'x.pal', 'x.dev', 'x.tooling')
FORBIDDEN_HEADLESS_LINK_LIBS = re.compile(
    r'(?:libgtk|libcairo|libpango|libX11|libwayland|libGL|libEGL|libvulkan|libwgpu|libskia|'
    r'/(?:AppKit|Cocoa|CoreGraphics|CoreText|Metal|MetalKit|QuartzCore|OpenGL)\.framework/)',
    re.I,
)
REQUIRED_FAMILIES = {'App/Window', 'KeyEvent/TextInput', 'Surface', 'Font', 'Transfer', 'VirtualAX'}
EXPECTED_HEADLESS_PACKAGES = ('x.app.scope', 'x.app.supervisor', 'x.app.handoff')
EXPECTED_HEADLESS_CLOSURE = ('x/app/scope.kova', 'x/app/supervisor.kova', 'x/app/handoff.kova')


def imports(text):
    clean = re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"', ' ', text, flags=re.S)
    return [(pkg, {item.strip().split()[0] for item in names.split(',') if item.strip()})
            for pkg, names in IMPORT.findall(clean)]


def public_only(text, packages):
    for pkg, symbols in imports(text):
        if pkg.startswith('std.'):
            continue
        allowed = set(packages.get(pkg, ()))
        if pkg not in packages or not symbols or symbols - allowed:
            raise ValueError(f'non-public consumer import {pkg} {sorted(symbols)}')
    if re.search(r'\b(?:extern|kova_gpu_\w+|kova_pal_\w+|kova_ui_host_\w+)\b', text):
        raise ValueError('consumer used a private ABI')


def headless_only(text, headless_packages):
    for pkg, _ in imports(text):
        if pkg.startswith('std.'):
            continue
        if any(pkg == p or pkg.startswith(p + '.') for p in FORBIDDEN_HEADLESS_DEP_PREFIXES):
            raise ValueError(f'headless module/consumer imported forbidden UI/renderer/GPU package {pkg}')
        if pkg not in headless_packages:
            raise ValueError(f'headless module/consumer imported non-headless package {pkg}')
    if re.search(r'\b(?:extern|kova_gpu_\w+|kova_pal_\w+|kova_ui_host_\w+)\b', text):
        raise ValueError('headless module/consumer referenced a private ABI')


def no_reverse(text):
    for name, _ in imports(text):
        if name == 'x.terminal' or name.startswith('x.terminal.'):
            raise ValueError(f'reverse dependency {name}')


def audit():
    metadata = json.loads((ROOT / CONTRACT).read_bytes())
    assert metadata['id'] == 'kova.ui.desktop.v1' and metadata['host_abi'] == 1
    assert metadata.get('schema_version') == '1.3'
    assert metadata.get('tested_kova') == '0.5.0-breaking'
    assert metadata.get('compiler_revision') == 'c553379fedce012616b94531eed01b7945a6a616'
    assert metadata.get('compiler_binary_sha256') == '9d603c94f306a626f90c0daee85d32a785aa491baa2565b679ac4135b3498b07'
    assert set(metadata.get('families', ())) == REQUIRED_FAMILIES
    header = ROOT / 'include/kova/ffi/kova_ui_host_abi.h'
    assert hashlib.sha256(header.read_bytes()).hexdigest() == metadata['host_header_sha256']

    headless_meta = metadata.get('headless_app_sdk', {})
    assert tuple(headless_meta.get('packages', ())) == EXPECTED_HEADLESS_PACKAGES
    assert tuple(headless_meta.get('module_closure', ())) == EXPECTED_HEADLESS_CLOSURE
    assert headless_meta.get('web_host_note') and 'std.task' in headless_meta['web_host_note']
    assert headless_meta.get('ownership_contract')

    for tree in ['x', 'cmd']:
        for file in (ROOT / tree).rglob('*.kova'):
            try:
                no_reverse(file.read_text(encoding='utf8'))
            except ValueError as e:
                raise ValueError(f'{file}: {e}') from e
    packages = metadata['packages']
    public_only((ROOT / INBOX).read_text(), packages)
    # Business code may import its own modules. Audit each one against the
    # installed contract and resolve only exports present in consumer sources.
    activity = (ROOT / BUSINESS_ACTIVITY).read_text()
    public_only(activity, packages)
    module = re.search(r'^package (examples\.\S+)', activity, re.M)[1]
    exports = re.findall(r'^pub (?:struct|enum|fn|type|const|trait) (\w+)', activity, re.M)
    public_only((ROOT / BUSINESS_MAIN).read_text(), {**packages, module: exports})
    headless_pkg_set = set(EXPECTED_HEADLESS_PACKAGES)
    headless_text = HEADLESS_APP_SDK_SAMPLE.read_text(encoding='utf8')
    public_only(headless_text, packages)
    headless_only(headless_text, headless_pkg_set)
    assert not FORBIDDEN_DBX_DOMAIN.search(headless_text), 'DBX domain leak in headless consumer'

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
    public_only(UI_KIT_FULL_SHOWCASE_SAMPLE.read_text(encoding='utf8'), packages)
    for bad in ['import x.infra.render.{RectF}', 'import x.ui.{Secret as Alias}',
                'import x.pal.sys', 'extern "c" fn kova_gpu_hidden()',
                'extern "C" fn kova_ui_host_create()',
                'import x.infra.render.display_list.{DisplayList}',
                'import x.ui.store.graph_identity.{StoreGraphIdentity}',
                'import x.dev.cdp_handlers.{CdpHandlerSuite}',
                'import x.tooling.sim.{run_kova_ui_sim_cli}',
                'import x.app.plugin.registry.{ContributionRegistry}',
                'import x.terminal.core.{Provider}']:
        try:
            if 'terminal' in bad:
                no_reverse(bad)
            else:
                public_only(bad, packages)
        except ValueError:
            continue
        raise AssertionError(f'negative test unexpectedly accepted {bad}')

    for bad_headless in ['import x.ui.{UiNode}', 'import x.ui.desktop.{DesktopWindow}',
                         'import x.infra.render.tape.{TapeRect}', 'import x.pal.effects.{io}']:
        try:
            headless_only(bad_headless, headless_pkg_set)
        except ValueError:
            continue
        raise AssertionError(f'headless negative test unexpectedly accepted {bad_headless}')

    mod = (ROOT / 'mod.kova').read_text(encoding='utf8')
    entries = re.findall(r'sdk.depend_on\(b.add_install_file\(b.path\("([^"]+)"\), "desktop-sdk/([^"]+)"', mod)
    assert entries and all(a == b for a, b in entries)
    paths = {Path(name) for name, _ in entries}
    assert CONTRACT in paths and len(paths) == len(entries)
    for rel in EXPECTED_HEADLESS_CLOSURE:
        assert Path(rel) in paths, f'missing headless closure entry in mod.kova: {rel}'

    definitions = {}
    for name in paths:
        assert (ROOT / name).is_file(), name
        if name.suffix != '.kova':
            continue
        source = (ROOT / name).read_text(encoding='utf8')
        assert not FORBIDDEN_SDK_DOMAIN.search(source), f'terminal domain leak in {name}'
        if name.as_posix() in EXPECTED_HEADLESS_CLOSURE:
            headless_only(source, headless_pkg_set)
            assert not FORBIDDEN_DBX_DOMAIN.search(source), f'DBX domain leak in headless module {name}'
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


def _run_headless_isolated_consumer(compiler, directory, sample_path, expected_marker):
    """Build & execute the headless App SDK consumer with ONLY the 3 headless modules on disk."""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / 'headless_downstream'
        for rel in EXPECTED_HEADLESS_CLOSURE:
            src = directory / rel
            dst = root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, dst)
        shutil.copyfile(sample_path, root / 'main.kova')
        out_bin = root / 'headless_app_sdk_consumer_bin'
        subprocess.run([compiler, 'build', 'main.kova', '-o', str(out_bin)],
                       cwd=root, check=True, timeout=180)
        if sys.platform == 'darwin':
            dyn = subprocess.check_output(['otool', '-L', str(out_bin)], text=True, timeout=30)
            needed = dyn.splitlines()[1:]
        elif sys.platform.startswith('linux') and shutil.which('readelf'):
            dyn = subprocess.check_output(['readelf', '-d', str(out_bin)], text=True, timeout=30)
            needed = [line for line in dyn.splitlines() if '(NEEDED)' in line]
        else:
            print(f"Headless linkage inspection unavailable on {sys.platform}", file=sys.stderr)
            needed = []
        for line in needed:
            assert not FORBIDDEN_HEADLESS_LINK_LIBS.search(line), (
                f'headless binary unexpectedly linked renderer/window/GPU library: {line}'
            )
        res = subprocess.run([str(out_bin)], cwd=root, check=True,
                             stdout=subprocess.PIPE, text=True, timeout=120)
        assert expected_marker in res.stdout, res.stdout
        print(f'[headless-isolated] {res.stdout.strip()}')


def _run_business_consumers(compiler, directory):
    """Use only installed files and application sources, without checkout imports."""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / 'downstream'
        shutil.copytree(directory, root)
        for rel in (INBOX, FILTER, BUSINESS_MAIN, BUSINESS_ACTIVITY):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / rel, root / rel)

        def drive(source, commands):
            binary = root / (source.stem if source == FILTER else source.parent.name)
            subprocess.run([compiler, 'build', str(source), '--verify-llvm', '-o', str(binary)],
                           cwd=root, check=True, timeout=180)
            return subprocess.run([str(binary)], input=commands, text=True, cwd=root, check=True,
                                  stdout=subprocess.PIPE, timeout=60).stdout.splitlines()

        drive(FILTER, '')
        lines = drive(INBOX, '7x4\n28\nq\n')
        assert [s.strip() for s in lines if s.startswith('  Unread')] == [
            'Unread  0', 'Unread  0', 'Unread  4', 'Unread  8'
        ], lines
        lines = drive(BUSINESS_MAIN, 'edit\nRosa\nsave\nquit\n')
        frames = [line.split() for line in lines if line.startswith('frame ')]
        assert [f[1] for f in frames] == ['0', '1', '2'], frames
        assert all(int(f[-1]) == 100000 and 0 < int(f[4]) - int(f[3]) < 100 for f in frames), frames
        assert 'Unsaved changes' in lines and 'Saved · Rosa' in lines, lines
        print('Installed SDK verified for inbox and desktop business process')


def run(directory, paths, compiler):
    actual = {p.relative_to(directory) for p in directory.rglob('*') if p.is_file()}
    assert actual == paths, actual ^ paths
    for name in paths:
        assert (directory / name).read_bytes() == (ROOT / name).read_bytes(), name
    assert not any(p.is_symlink() for p in directory.rglob('*'))
    _run_business_consumers(compiler, directory)
    _run_headless_isolated_consumer(
        compiler, directory, HEADLESS_APP_SDK_SAMPLE,
        'desktop-sdk.v1 headless_app_sdk_consumer PASS (KOV-1720)',
    )
    _run_one_consumer(
        compiler, directory, HEADLESS_APP_SDK_SAMPLE, 'headless_app_sdk_consumer.kova',
        'desktop-sdk.v1 headless_app_sdk_consumer PASS (KOV-1720)',
    )
    _run_one_consumer(compiler, directory, SAMPLE, 'main.kova', 'desktop-sdk.v1 model passed')
    _run_one_consumer(compiler, directory, PAINT_SAMPLE, 'paint_consumer.kova', 'desktop-sdk.v1.2 paint consumer passed')
    _run_one_consumer(compiler, directory, WAVE_A_SAMPLE, 'wave_a.kova', 'rich_surfaces_wave_a PASS')
    _run_one_consumer(compiler, directory, WAVE_B_SAMPLE, 'wave_b.kova', 'rich_surfaces_wave_b PASS')
    _run_one_consumer(compiler, directory, VP_SESSION_SAMPLE, 'vp_session.kova', 'viewport_session_lifecycle PASS')
    _run_one_consumer(compiler, directory, TEXT_MAPPING_SAMPLE, 'text_mapping_consumer.kova', 'fulltext_ax_and_text_mapping PASS')
    _run_one_consumer(compiler, directory, SNAPSHOT_SIGNAL_SAMPLE, 'snapshot_signal_consumer.kova', 'snapshot_signal PASS (KOV-1682)')
    _run_one_consumer(compiler, directory, DRAWN_COMPONENT_SAMPLE, 'drawn_component_consumer.kova', 'drawn_component_lifecycle PASS (KOV-1683 + KOV-1763 M2)')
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
    _run_one_consumer(compiler, directory, UI_KIT_FULL_SHOWCASE_SAMPLE, 'ui_kit_full_showcase_consumer.kova', 'ui_kit_full_showcase PASS (KOV-1710)')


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
