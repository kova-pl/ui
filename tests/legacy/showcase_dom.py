"""Pre-KOV-1752 DOM contract. Run against a previously exported SSR directory.

The renderer and its atomic CSS were removed in #269. This historical
comparison does not describe the current canvas web host.
"""

from pathlib import Path
import re
import sys

web = Path(sys.argv[1])
html = (web / "index.html").read_text()
css = (web / "app.css").read_text()
assert "Kova UI Showcase" in html
assert "Ship the perceptual review." in html
assert "Canvas · Shader · GpuView" in html
for label in ("ShaderView", "Canvas", "GpuView", "Note"):
    assert f">{label}</span>" in html, label
assert "data-kova-on-click=" in html
assert "data-kova-on-input=" in html
assert "data-kova-wgsl=" in html
assert "<canvas" in html
assert (web / "kova-ui-shader.mjs").is_file()
rules = dict(re.findall(r"\.([\w-]+)\{([^}]+)\}", css))
for token in (
    "display:flex", "flex:1", "gap:16px", "max-width:928px", "min-width:256px",
    "width:528px", "width:256px", "padding:16px", "border-radius:8px",
    "box-shadow:0 1px 2px #0003", "align-items:center", "justify-content:center",
    "justify-content:space-between", "font-size:12px", "font-size:20px",
):
    assert token in rules.values(), token
inputs = re.findall(r'<input\b[^>]*\bclass="([^"]+)"', html)
note_classes, = inputs
note_styles = {rules[token] for token in note_classes.split()}
assert {"background-color:#f5f7fbff", "border-color:#526078ff", "border-width:1px"} <= note_styles
assert any(web.glob("*.kview")), "web build did not emit a KView module"
