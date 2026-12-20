"""Executable report builder (`report.md`, `report.html`, `assets/*.png`, `assets/*.mp4`,
`evidence-manifest.json`) reusing `tools/ui_dev_session/evidence_bundle.py` (`KOV-1733`).
"""

from __future__ import annotations

import dataclasses
import hashlib
import html
import json
import pathlib
import shutil
import subprocess
import tempfile
from typing import TYPE_CHECKING, Any, Callable

from tools.ui_dev_session.evidence_bundle import (
    save_evidence_bundle,
    verify_and_load_evidence_bundle,
)

if TYPE_CHECKING:
    from tools.ui_test.harness import FrameBarrierReceipt, UiTestContext


@dataclasses.dataclass(frozen=True)
class Mp4RecordingResult:
    name: str
    relative_path: str
    absolute_path: str
    caption: str
    fps: float
    step_ms: int
    scripted_duration_ms: int
    frame_count: int
    timestamps_ms: tuple[int, ...]
    file_size_bytes: int
    sha256: str
    codec: str
    probed_duration_sec: float | None
    probed_nb_frames: int | None
    playable_verified: bool


def verify_mp4_with_ffprobe(mp4_path: str | pathlib.Path) -> dict[str, Any]:
    """Verifies an MP4 file using `ffprobe` (or ISO-BMFF header check if ffprobe is absent)."""
    path = pathlib.Path(mp4_path)
    raw = path.read_bytes()
    has_ftyp = len(raw) >= 12 and raw[4:8] == b"ftyp"
    ffprobe_bin = shutil.which("ffprobe")
    if ffprobe_bin:
        proc = subprocess.run(
            [
                ffprobe_bin,
                "-v",
                "error",
                "-select_streams",
                "v:0",
                "-show_entries",
                "stream=codec_name,width,height,nb_frames,r_frame_rate,pix_fmt",
                "-show_entries",
                "format=duration,format_name,size",
                "-of",
                "json",
                str(path),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode == 0:
            parsed = json.loads(proc.stdout)
            streams = parsed.get("streams") or []
            fmt = parsed.get("format") or {}
            vstream = streams[0] if streams else {}
            dur = float(fmt["duration"]) if fmt.get("duration") not in (None, "N/A") else None
            nb_frames = (
                int(vstream["nb_frames"])
                if vstream.get("nb_frames") not in (None, "N/A")
                else None
            )
            return {
                "verifier": "ffprobe",
                "valid": bool(has_ftyp and streams and dur is not None and dur > 0),
                "has_ftyp": has_ftyp,
                "codec": str(vstream.get("codec_name", "")),
                "pix_fmt": str(vstream.get("pix_fmt", "")),
                "width": int(vstream.get("width", 0) or 0),
                "height": int(vstream.get("height", 0) or 0),
                "nb_frames": nb_frames,
                "duration_sec": dur,
                "format_name": str(fmt.get("format_name", "")),
            }
        return {
            "verifier": "ffprobe",
            "valid": False,
            "has_ftyp": has_ftyp,
            "error": proc.stderr.strip(),
        }
    return {
        "verifier": "iso_bmff_fallback",
        "valid": has_ftyp and b"moov" in raw and b"mdat" in raw,
        "has_ftyp": has_ftyp,
        "codec": "unknown",
        "duration_sec": None,
        "nb_frames": None,
    }


class UiTestReport:
    """Collects Markdown sections, PNG screenshots, fixed-UiClock MP4 recordings, and
    seals an immutable `EvidenceBundle` + `report.md` + `report.html` + `evidence-manifest.json`.
    """

    def __init__(self, ctx: "UiTestContext") -> None:
        self._ctx = ctx
        self.assets_dir = ctx.output_dir / "assets"
        self.assets_dir.mkdir(parents=True, exist_ok=True)
        self._entries: list[dict[str, Any]] = []
        self.png_assets: list[dict[str, Any]] = []
        self.mp4_assets: list[Mp4RecordingResult] = []
        self._latest_png_bytes: bytes | None = None
        self.finalized: bool = False
        self.manifest: dict[str, Any] | None = None

    def write_markdown(self, markdown_text: str) -> None:
        self._entries.append({"kind": "markdown", "text": markdown_text})

    def capture_png(
        self,
        name: str,
        caption: str,
        *,
        require_complete_frame: bool | None = None,
    ) -> dict[str, Any]:
        """Captures a frame-barrier verified PNG into `assets/<name>.png` and appends it to the report."""
        receipt: FrameBarrierReceipt = self._ctx.wait_for_frame_barrier(
            capture_pixels=True,
            require_complete_frame=require_complete_frame,
        )
        assert receipt.png_bytes is not None
        safe_name = name if name.endswith(".png") else f"{name}.png"
        out_path = self.assets_dir / safe_name
        out_path.write_bytes(receipt.png_bytes)
        self._latest_png_bytes = receipt.png_bytes
        rel_path = f"assets/{safe_name}"
        meta = {
            "name": safe_name,
            "relative_path": rel_path,
            "caption": caption,
            "build_identity": receipt.build_identity,
            "instance_id": receipt.instance_id,
            "state_revision": receipt.state_revision,
            "frame_id": receipt.frame_id,
            "ui_clock_ms": receipt.ui_clock_ms,
            "capture_kind": receipt.capture_kind,
            "unrendered_native_islands": [dataclasses.asdict(u) for u in receipt.unrendered_native_islands],
            "size_bytes": len(receipt.png_bytes),
            "sha256": receipt.png_sha256,
        }
        self.png_assets.append(meta)
        self._entries.append({"kind": "png", **meta})
        return meta

    def record_mp4(
        self,
        name: str,
        caption: str,
        *,
        duration_ms: int,
        step_ms: int,
        on_step: Callable[[int, int], None] | None = None,
    ) -> Mp4RecordingResult:
        """Records an MP4 video by stepping the deterministic `UiTestClock` via `film(...)`,
        waiting on a frame barrier per step, and encoding the frame sequence with `ffmpeg`.
        """
        if step_ms <= 0:
            raise ValueError("step_ms must be positive")
        if duration_ms <= 0:
            raise ValueError("duration_ms must be positive")
        if duration_ms % step_ms != 0:
            raise ValueError(
                f"duration_ms ({duration_ms}) must be an exact multiple of step_ms ({step_ms}) "
                "to keep video framerate, frame count, and scripted duration consistent"
            )
        ffmpeg_bin = shutil.which("ffmpeg")
        if not ffmpeg_bin:
            raise RuntimeError("ffmpeg is required for MP4 export")

        safe_name = name if name.endswith(".mp4") else f"{name}.mp4"
        out_path = self.assets_dir / safe_name
        fps = 1000.0 / float(step_ms)

        captured_frames: list[tuple[int, bytes]] = []

        def _sample(elapsed_ms: int, now_ms: int) -> None:
            if on_step is not None:
                on_step(elapsed_ms, now_ms)
            # Every step uses the same frame barrier & capture provenance honesty check
            receipt = self._ctx.wait_for_frame_barrier(capture_pixels=True)
            assert receipt.png_bytes is not None
            captured_frames.append((elapsed_ms, receipt.png_bytes))
            self._latest_png_bytes = receipt.png_bytes

        # Note: film(duration_ms - step_ms, step_ms, ...) produces exactly `duration_ms // step_ms` frames
        # so that at `fps = 1000 / step_ms`, encoded video duration equals `duration_ms / 1000.0` seconds!
        frame_span_ms = duration_ms - step_ms
        timestamps = self._ctx.clock.film(frame_span_ms, step_ms, _sample)

        with tempfile.TemporaryDirectory(prefix="kova_ui_mp4_frames_") as tmpdir:
            tmp_path = pathlib.Path(tmpdir)
            for idx, (_, png_bytes) in enumerate(captured_frames):
                (tmp_path / f"frame_{idx:05d}.png").write_bytes(png_bytes)

            cmd = [
                ffmpeg_bin,
                "-y",
                "-framerate",
                f"{fps:.6f}",
                "-i",
                str(tmp_path / "frame_%05d.png"),
                "-c:v",
                "libx264",
                "-pix_fmt",
                "yuv420p",
                "-movflags",
                "+faststart",
                str(out_path),
            ]
            proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
            if proc.returncode != 0:
                raise RuntimeError(f"ffmpeg MP4 encoding failed: {proc.stderr.strip()}")

        probe = verify_mp4_with_ffprobe(out_path)
        mp4_bytes = out_path.read_bytes()
        rel_path = f"assets/{safe_name}"
        result = Mp4RecordingResult(
            name=safe_name,
            relative_path=rel_path,
            absolute_path=str(out_path),
            caption=caption,
            fps=fps,
            step_ms=step_ms,
            scripted_duration_ms=duration_ms,
            frame_count=len(captured_frames),
            timestamps_ms=tuple(timestamps),
            file_size_bytes=len(mp4_bytes),
            sha256=hashlib.sha256(mp4_bytes).hexdigest(),
            codec=str(probe.get("codec", "h264")),
            probed_duration_sec=probe.get("duration_sec"),
            probed_nb_frames=probe.get("nb_frames"),
            playable_verified=bool(probe.get("valid", False)),
        )
        self.mp4_assets.append(result)
        self._entries.append({"kind": "mp4", **dataclasses.asdict(result)})
        return result

    def finalize(
        self,
        *,
        passed: bool,
        failure_stage: str = "",
        failure_code: str = "",
        failure_message: str = "",
    ) -> dict[str, Any]:
        """Seals the EvidenceBundle and writes `report.md`, `report.html`, and `evidence-manifest.json`.
        Always preserves all already-collected PNGs, MP4s, actions, and receipts even when `passed=False`.
        """
        ctx = self._ctx
        identity = ctx.build_evidence_identity()
        env = ctx.build_environment_fingerprint()

        nodes = ctx.target.semantic_nodes() if ctx.target is not None else []
        dom_tree = {
            "root": ctx.test_name,
            "viewport": dataclasses.asdict(ctx.viewport),
            "nodes": [n.to_ax_dict() for n in nodes],
        }
        ax_tree = {
            "virtual_ax_nodes": [n.to_ax_dict() for n in nodes if n.virtual_ax],
            "all_nodes": [n.to_ax_dict() for n in nodes],
        }

        screenshot_bytes = self._latest_png_bytes
        if screenshot_bytes is None and ctx.target is not None and ctx.capture_kind != "SimSemanticOnly":
            try:
                rec = ctx.wait_for_frame_barrier(capture_pixels=True, require_complete_frame=False)
                screenshot_bytes = rec.png_bytes
            except Exception:
                screenshot_bytes = None

        bundle_id = f"bundle-{ctx.run_id}"
        bundle_root = ctx.output_dir / "evidence_bundles"
        bundle_manifest = save_evidence_bundle(
            bundle_root,
            bundle_id=bundle_id,
            identity=identity,
            environment=env,
            screenshot_png=screenshot_bytes,
            dom_tree=dom_tree,
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=ctx.actions,
            stage_latencies=ctx.stage_latencies,
            logs=ctx.logs,
            diagnostics=ctx.diagnostics,
            assertion_passed=passed,
            failure_stage=failure_stage,
            failure_code=failure_code,
            failure_message=failure_message,
        )
        bundle_dir = bundle_root / bundle_id
        bundle_verification = verify_and_load_evidence_bundle(bundle_dir)

        # Render report.md
        md_lines: list[str] = [
            f"# UI Test Report: `{ctx.test_name}`",
            "",
            f"- **Status**: `{'PASSED' if passed else 'FAILED'}`",
            f"- **Run ID**: `{ctx.run_id}`",
            f"- **Build Identity**: `{identity.build_identity}` (`{identity.source_revision}`)",
            f"- **Instance / Frame**: `{identity.target_id}` / frame `{identity.frame_id}` (state_revision `{identity.state_revision}`)",
            f"- **Capture Kind**: `{ctx.capture_kind}`",
            f"- **Evidence Bundle**: `evidence_bundles/{bundle_id}/bundle-manifest.json` (verdict: `{bundle_manifest['verdict']}`)",
            "",
        ]
        if not passed and failure_message:
            md_lines.extend(
                [
                    "## Failure Summary",
                    "",
                    f"- **Stage**: `{failure_stage or 'verification'}`",
                    f"- **Code**: `{failure_code or 'ASSERTION_FAILED'}`",
                    f"- **Message**: {failure_message}",
                    "",
                ]
            )

        for entry in self._entries:
            if entry["kind"] == "markdown":
                md_lines.append(entry["text"])
                md_lines.append("")
            elif entry["kind"] == "png":
                md_lines.append(
                    f"![{entry['caption']}]({entry['relative_path']})  \n"
                    f"*Frame {entry['frame_id']} · clock={entry['ui_clock_ms']}ms · rev={entry['state_revision']} · sha256={entry['sha256'][:12]}*"
                )
                md_lines.append("")
            elif entry["kind"] == "mp4":
                dur_str = (
                    f"{entry['probed_duration_sec']:.3f}s"
                    if entry.get("probed_duration_sec") is not None
                    else f"{entry['scripted_duration_ms'] / 1000.0:.3f}s"
                )
                md_lines.append(
                    f"- **Video**: [{entry['caption']}]({entry['relative_path']}) "
                    f"(`{entry['codec']}`, {entry['frame_count']} frames, duration={dur_str}, step={entry['step_ms']}ms)"
                )
                md_lines.append("")

        report_md_path = ctx.output_dir / "report.md"
        report_md_path.write_text("\n".join(md_lines).rstrip() + "\n", encoding="utf-8")

        # Render report.html (playable embedded <video> + inline <img>)
        html_blocks: list[str] = [
            "<!doctype html>",
            "<html lang='en'><head><meta charset='utf-8'>",
            f"<title>UI Test Report: {html.escape(ctx.test_name)}</title>",
            "<style>body{font-family:system-ui,sans-serif;max-width:960px;margin:2rem auto;background:#0d1117;color:#e6edf3;padding:0 1rem;}"
            "figure{margin:1.5rem 0;padding:1rem;background:#161b22;border:1px solid #30363d;border-radius:8px;}"
            "img,video{max-width:100%;border-radius:4px;border:1px solid #30363d;}"
            ".badge-pass{color:#3fb950;font-weight:700;}.badge-fail{color:#f85149;font-weight:700;}</style>",
            "</head><body>",
            f"<h1>UI Test Report: <code>{html.escape(ctx.test_name)}</code></h1>",
            f"<p>Status: <span class='{'badge-pass' if passed else 'badge-fail'}'>{'PASSED' if passed else 'FAILED'}</span> · "
            f"Run: <code>{html.escape(ctx.run_id)}</code> · Frame: <code>{identity.frame_id}</code></p>",
        ]
        for entry in self._entries:
            if entry["kind"] == "markdown":
                html_blocks.append(f"<section><pre>{html.escape(entry['text'])}</pre></section>")
            elif entry["kind"] == "png":
                html_blocks.append(
                    f"<figure><img src='{html.escape(entry['relative_path'])}' alt='{html.escape(entry['caption'])}'/>"
                    f"<figcaption>{html.escape(entry['caption'])} (frame {entry['frame_id']}, clock {entry['ui_clock_ms']}ms)</figcaption></figure>"
                )
            elif entry["kind"] == "mp4":
                html_blocks.append(
                    f"<figure><video controls preload='metadata' src='{html.escape(entry['relative_path'])}'></video>"
                    f"<figcaption>{html.escape(entry['caption'])} ({entry['frame_count']} frames, codec {html.escape(entry['codec'])})</figcaption></figure>"
                )
        html_blocks.append("</body></html>")
        report_html_path = ctx.output_dir / "report.html"
        report_html_path.write_text("\n".join(html_blocks) + "\n", encoding="utf-8")

        # Machine-readable evidence-manifest.json
        manifest = {
            "schema": "kova.ui.test_report_evidence.v1",
            "test_name": ctx.test_name,
            "run_id": ctx.run_id,
            "passed": bool(passed),
            "failure": {
                "stage": failure_stage,
                "code": failure_code,
                "message": failure_message,
            },
            "identity": dataclasses.asdict(identity),
            "environment": dataclasses.asdict(env),
            "capture_kind": ctx.capture_kind,
            "report_md": "report.md",
            "report_html": "report.html",
            "evidence_bundle": {
                "bundle_id": bundle_id,
                "manifest_path": f"evidence_bundles/{bundle_id}/bundle-manifest.json",
                "verdict": bundle_manifest["verdict"],
                "verified_valid": bool(bundle_verification["valid"]),
                "verified_passed": bool(bundle_verification["passed"]),
            },
            "png_assets": list(self.png_assets),
            "mp4_assets": [dataclasses.asdict(m) for m in self.mp4_assets],
            "actions": [dataclasses.asdict(a) for a in ctx.actions],
            "assertions": list(ctx.assertions),
            "mutation_receipts": list(ctx.mutation_receipts),
            "diagnostics": list(ctx.diagnostics),
        }
        manifest_path = ctx.output_dir / "evidence-manifest.json"
        manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        self.finalized = True
        self.manifest = manifest
        return manifest
