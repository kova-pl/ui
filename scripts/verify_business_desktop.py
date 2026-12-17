"""Launch fresh AppKit hosts against a built Kova app, retaining per-frame evidence."""

import argparse
import hashlib
from pathlib import Path
import platform
import re
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path, help="New directory for logs and view captures")
    parser.add_argument("--app", type=Path, default=ROOT / "kova-out/bin/business_desktop")
    args = parser.parse_args()
    app = args.app.resolve()
    if platform.system() != "Darwin":
        parser.error("requires macOS with a graphical login and swiftc")
    if not app.is_file():
        parser.error("build the -Dbusiness=true target first")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    revision = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    dirty = subprocess.check_output(["git", "status", "--short", "--", "examples/business_desktop",
                                     "scripts/verify_business_desktop.*"], cwd=ROOT, text=True)
    report = [f"Verification checkout {revision}", platform.platform(), f"App {digest(app)}", dirty]
    pages = []
    with tempfile.TemporaryDirectory() as temp:
        check = Path(temp) / "verify"
        subprocess.run(["swiftc", "-swift-version", "5", "examples/business_desktop/Inbox.swift",
                        "scripts/verify_business_desktop.swift", "-o", check], cwd=ROOT, check=True)
        report.append(f"Verifier {digest(check)}")
        for launch in range(2):
            screenshot = output / f"content-{launch}.png"
            log = output / f"frames-{launch}.txt"
            with log.open("w") as stream:
                subprocess.run([check, app, screenshot], cwd=ROOT, stdout=stream,
                               stderr=subprocess.STDOUT, check=True, timeout=60)
            evidence = log.read_text()
            frames = re.search(r"PASS frame=(\d+) pixels=(\d+x\d+)", evidence)
            samples = [int(n) / 1e6 for n in re.findall(r"^pageNs=(\d+)", evidence, re.M)]
            if not frames or len(samples) != 24 or screenshot.read_bytes()[:8] != b"\x89PNG\r\n\x1a\n":
                raise RuntimeError(f"missing acceptance evidence in {log}")
            pages.extend(samples)
            report.append(f"Launch {launch} {frames[0]} {digest(screenshot)}")
    report.append(f"Page action to display pass, n={len(pages)}, median {statistics.median(pages):.3f} ms")
    summary = "\n".join(report)
    (output / "report.txt").write_text(summary + "\n")
    print(summary)


if __name__ == "__main__":
    main()
