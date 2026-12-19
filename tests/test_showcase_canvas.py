"""Check the KOV-1752 canvas bundle separately from the historical SSR suite."""

from hashlib import sha256
import json
import os
from pathlib import Path
from tempfile import TemporaryDirectory

from test_showcase import SOURCE, check_hosts, check_view, run


def build(output, cache):
    run("build", SOURCE, "--target=web", "-o", output, env={"KOVA_CACHE_DIR": str(cache)})
    html = (output / "index.html").read_text()
    assert '<canvas id="kova-canvas">' in html
    assert 'src="./kova-ui-boot.mjs"' in html
    assert "data-kova-on-" not in html
    for name in ("boot", "shader", "a11y", "agent", "webmcp", "input"):
        assert (output / f"kova-ui-{name}.mjs").stat().st_size > 0
    artifact, = output.glob("*.view.json")
    assert json.loads(artifact.read_bytes())["schema"] == "kova.view_hir.v1"
    return artifact


def main():
    with TemporaryDirectory(prefix="kova-canvas-") as work:
        temp = Path(work)
        # The compiler normally launches background cache maintenance. Its
        # lock files must not race removal of this private temporary cache.
        os.environ["KOVA_CACHE_GC_INTERVAL_SECONDS"] = "disabled"
        os.environ["KOVA_CACHE_DIR"] = str(temp / "check")
        hir, unit = check_view(temp)
        run("--round-trip", hir)
        first = build(temp / "web", temp / "hot")
        assert first.name.removesuffix(".view.json") == str(unit["view_id"])
        content = first.read_bytes()
        stamp = first.stat().st_mtime_ns
        hot = build(temp / "web", temp / "hot")
        assert hot.read_bytes() == content
        assert hot.stat().st_mtime_ns == stamp
        cold = build(temp / "independent", temp / "cold")
        assert cold.read_bytes() == content
        print("ViewHIR round trip and hot/cold ViewHIR", first.name, sha256(content).hexdigest(), flush=True)
        check_hosts(temp)


if __name__ == "__main__":
    main()
