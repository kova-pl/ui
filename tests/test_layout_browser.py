"""Compare the layout parity probes with bare divs in headless Chromium."""

import html
import json
import math
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path
from tempfile import TemporaryDirectory


FIXTURE = """<!doctype html>
<meta charset="utf-8">
<style>
* { box-sizing: border-box }
body { margin: 0 }
.flex { display: flex }
.flex > div { min-width: 0 }
.wrap, .reverse {
    width: 240px; height: 120px; flex-flow: row wrap; gap: 12px 10px;
    align-items: flex-start; align-content: space-between;
}
.wrap > div, .reverse > div { width: 100px; height: 20px }
.wrap > div:nth-child(2), .reverse > div:nth-child(2) { align-self: flex-end }
.wrap > div:nth-child(3), .reverse > div:nth-child(3) { order: -1 }
.wrap > div:nth-child(n+3), .reverse > div:nth-child(n+3) { height: 30px }
.reverse { flex-flow: row-reverse wrap-reverse; align-content: flex-start }
.grow { width: 300px; height: 100px; column-gap: 10px }
.grow > div:nth-child(1) { flex: 1 1 60px; max-width: 80px }
.grow > div:nth-child(2) { flex: 2 1 40px }
.grow > div:nth-child(3) { flex: 1 1 50px }
.shrink { width: 200px; height: 100px }
.shrink > div:nth-child(1) { flex: 0 1 120px; min-width: 100px }
.shrink > div:nth-child(2) { flex: 0 1 100px }
.shrink > div:nth-child(3) { flex: 0 1 80px }
.grid {
    display: grid; width: 400px; height: 180px; gap: 8px 10px;
    grid-template-columns: 80px auto 1fr 2fr; grid-template-rows: 30px auto 1fr;
}
.grid > div:nth-child(1) { grid-column: 1; grid-row: 1 }
.grid > div:nth-child(2) { grid-column: 2; grid-row: 1; width: 60px; height: 20px }
.grid > div:nth-child(3) { grid-column: 3 / span 2; grid-row: 1 / span 2 }
.grid > div:nth-child(4) { grid-column: 1 / span 2; grid-row: 2; height: 24px }
.grid > div:nth-child(6) { grid-column: 2 / span 3; grid-row: 3 }
.grid > div:nth-child(7) { grid-column: 3; grid-row: 3 }
.inset {
    position: relative; flex-direction: column; width: 320px; height: 500px;
    --safe-bottom: 34px; --keyboard: 190px;
    padding: 28px 9px calc(4px + max(var(--safe-bottom), var(--keyboard))) 11px;
}
.inset > div:first-child { flex-grow: 1 }
.inset > div:last-child { position: absolute; top: 28px; left: 11px; width: 24px; height: 14px }
</style>
<div class="probe flex wrap"><div></div><div></div><div></div><div></div></div>
<div class="probe flex reverse"><div></div><div></div><div></div><div></div></div>
<div class="probe flex grow"><div></div><div></div><div></div></div>
<div class="probe flex shrink"><div></div><div></div><div></div></div>
<div class="probe grid"><div></div><div></div><div></div><div></div><div></div><div></div><div></div></div>
<div class="probe flex inset"><div></div><div></div></div>
<div class="probe flex inset" style="--keyboard:0px"><div></div><div></div></div>
<pre id="kova-parity"></pre>
<script>
const rects = [...document.querySelectorAll(".probe")].flatMap(parent => {
    const origin = parent.getBoundingClientRect();
    return [...parent.children].map(node => {
        const rect = node.getBoundingClientRect();
        return [rect.x - origin.x, rect.y - origin.y, rect.width, rect.height];
    });
});
document.querySelector("#kova-parity").textContent = JSON.stringify(rects);
</script>
"""


def main():
    engine, browser = sys.argv[1:]
    native = subprocess.run([engine, "--browser-rects"], check=True, capture_output=True, text=True, timeout=10)
    engine_rects = [json.loads(line) for line in native.stdout.splitlines()]
    with TemporaryDirectory(prefix="kova-parity-", dir=Path.cwd()) as temp:
        folder = Path(temp)
        fixture = folder / "bare-divs.html"
        fixture.write_text(FIXTURE, encoding="utf-8")
        command = [browser, "--headless", "--disable-gpu", "--no-first-run",
                   "--disable-background-networking", "--disable-component-update",
                   "--disable-extensions", "--disable-sync", "--no-default-browser-check",
                   f"--user-data-dir={folder / 'profile'}", "--dump-dom", fixture.as_uri()]
        if getattr(os, "geteuid", lambda: -1)() == 0 or os.environ.get("CI"):
            command.insert(1, "--no-sandbox")
        stdout, stderr = folder / "dom.html", folder / "browser.log"
        snapshot = re.compile(r'<pre id="kova-parity">(\[.+?\])</pre>')
        # The fixture is complete as soon as Chromium returns the DOM.
        # An installed browser can continue running helpers during teardown.
        with stdout.open("wb") as dom, stderr.open("wb") as log:
            with subprocess.Popen(command, stdout=dom, stderr=log, start_new_session=os.name != "nt") as process:
                try:
                    deadline = time.monotonic() + 30
                    while True:
                        status = process.poll()
                        match = snapshot.search(stdout.read_text(errors="replace"))
                        if match:
                            break
                        if status is not None or time.monotonic() >= deadline:
                            raise RuntimeError(f"Chromium did not return the fixture rectangles: "
                                               f"{stderr.read_text(errors='replace')}")
                        time.sleep(0.05)
                finally:
                    try:
                        process.wait(timeout=1)
                    except subprocess.TimeoutExpired:
                        if os.name == "nt":
                            process.kill()
                        else:
                            try:
                                os.killpg(process.pid, signal.SIGKILL)
                            except ProcessLookupError:
                                pass
                        process.wait(timeout=3)
        browser_rects = json.loads(html.unescape(match[1]))
    if len(engine_rects) != len(browser_rects):
        raise RuntimeError(f"expected {len(browser_rects)} rectangles, got {len(engine_rects)}")
    for i, (native, browser) in enumerate(zip(engine_rects, browser_rects)):
        if not all(math.isclose(a, b, abs_tol=1 / 64) for a, b in zip(native, browser)):
            raise RuntimeError(f"rectangle {i}: native {native}, Chromium {browser}")
    print(f"Compared {len(browser_rects)} rectangles against Chromium")


if __name__ == "__main__":
    main()
