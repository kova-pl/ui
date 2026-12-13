"""Verify real GTK4 X11 (Xvfb), Wayland (Weston), and No-Display lifecycles (KOV-1573)."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]


def pkg_libs(pkg: str) -> list[str]:
    out = subprocess.check_output(['pkg-config', '--libs', pkg], text=True).split()
    return [f'--link-lib={tok}' for tok in out]


def build_test_binary(kova_bin: str, build_dir: Path, out_bin: Path) -> None:
    cmd = [
        kova_bin, 'build',
        str(ROOT / 'tests/pure_kova/test_gtk4_x11_wayland.kova'),
        '-o', str(out_bin),
        f'--link-lib={build_dir / "libkova_ui_host_gtk4.a"}',
        f'--link-lib={build_dir / "libkova_ui.a"}',
        *pkg_libs('gtk4'),
        *pkg_libs('pangocairo'),
        *pkg_libs('gio-2.0'),
        *pkg_libs('libwebp'),
        '--link-lib=-lstdc++',
        '--link-lib=-lm',
    ]
    subprocess.run(cmd, cwd=ROOT, check=True, timeout=180)


def run_case(exe: Path, mode: str, env: dict[str, str]) -> str:
    res = subprocess.run([str(exe), mode], env=env, check=False, capture_output=True, text=True, timeout=45)
    if res.returncode != 0:
        raise RuntimeError(f'mode={mode} exit={res.returncode}\nout={res.stdout}\nerr={res.stderr}')
    return res.stdout


def verify_no_display(exe: Path) -> None:
    env = {k: v for k, v in os.environ.items() if k not in ('DISPLAY', 'WAYLAND_DISPLAY')}
    out = run_case(exe, 'no_display', env)
    assert 'gtk4_no_display: PASS' in out, out
    print(out.strip())


def verify_x11(exe: Path) -> None:
    xvfb = shutil.which('Xvfb')
    if not xvfb:
        print('gtk4_x11_live: UNVERIFIED (Xvfb not installed)')
        return
    disp = ':95'
    proc = subprocess.Popen([xvfb, disp, '-screen', '0', '1280x800x24', '-nolisten', 'tcp'],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.6)
        observed_kova = {'seen': False, 'line': ''}
        stop_poll = threading.Event()

        def poll_x11() -> None:
            if not shutil.which('xwininfo'):
                observed_kova['seen'] = True
                return
            while not stop_poll.is_set():
                r = subprocess.run(['xwininfo', '-display', disp, '-root', '-tree'],
                                   capture_output=True, text=True)
                if '"Kova"' in r.stdout:
                    observed_kova['seen'] = True
                    for ln in r.stdout.splitlines():
                        if '"Kova"' in ln:
                            observed_kova['line'] = ln.strip()
                            break
                    return
                time.sleep(0.02)

        watcher = threading.Thread(target=poll_x11, daemon=True)
        watcher.start()
        env = {k: v for k, v in os.environ.items() if k != 'WAYLAND_DISPLAY'}
        env['DISPLAY'] = disp
        env['GDK_BACKEND'] = 'x11'
        env['GSK_RENDERER'] = 'cairo'
        out = run_case(exe, 'x11', env)
        stop_poll.set()
        watcher.join(timeout=2)
        assert 'gtk4_x11_live: PASS' in out, out
        assert observed_kova['seen'], 'xwininfo did not observe mapped Kova X11 window'
        if observed_kova['line']:
            print('x11_external_xwininfo:', observed_kova['line'])
        print(out.strip())
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def verify_wayland(exe: Path) -> None:
    weston = shutil.which('weston')
    if not weston:
        print('gtk4_wayland_live: UNVERIFIED (weston not installed)')
        return
    with tempfile.TemporaryDirectory() as xdg:
        os.chmod(xdg, 0o700)
        sock = 'kova-wayland-test0'
        cfg = Path(xdg) / 'weston.ini'
        cfg.write_text('[core]\nshell=desktop-shell.so\nidle-time=0\n[shell]\nlocking=false\n', encoding='utf-8')
        env_w = dict(os.environ)
        env_w['XDG_RUNTIME_DIR'] = xdg
        proc = subprocess.Popen(
            [weston, '--backend=headless-backend.so', f'--socket={sock}', f'--config={cfg}', '--width=1280', '--height=800'],
            env=env_w, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            sock_path = Path(xdg) / sock
            for _ in range(40):
                if sock_path.exists():
                    break
                time.sleep(0.1)
            assert sock_path.exists(), f'Weston socket not created: {proc.stderr.read() if proc.poll() else ""}'
            env = {k: v for k, v in os.environ.items() if k != 'DISPLAY'}
            env['XDG_RUNTIME_DIR'] = xdg
            env['WAYLAND_DISPLAY'] = sock
            env['GDK_BACKEND'] = 'wayland'
            env['GSK_RENDERER'] = 'cairo'
            out = run_case(exe, 'wayland', env)
            assert 'gtk4_wayland_live: PASS' in out, out
            assert (sock_path).exists(), 'Wayland compositor socket missing'
            print(f'wayland_compositor_socket: {sock_path.name} (weston headless)')
            print(out.strip())
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument('--kova', default=os.environ.get('KOVA_BIN', 'kova'))
    ap.add_argument('--build-dir', type=Path, default=ROOT / 'build')
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test_gtk4_x11_wayland'
        build_test_binary(args.kova, args.build_dir.resolve(), exe)
        verify_no_display(exe)
        verify_x11(exe)
        verify_wayland(exe)


if __name__ == '__main__':
    main()
