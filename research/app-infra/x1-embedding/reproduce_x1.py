#!/usr/bin/env python3
"""Reproducible verification harness for X1 embedding feasibility matrix (KOV-939)."""
import json
from pathlib import Path

MATRIX_PATH = Path(__file__).resolve().parent / "prototype_matrix.v1.json"


def summarize_matrix():
    data = json.loads(MATRIX_PATH.read_text(encoding="utf-8"))
    summary = {
        "experiment_id": data["experiment_id"],
        "candidate_count": len(data["candidates"]),
        "all_precompiled_available": all(c["precompiled_binary_available"] for c in data["candidates"]),
        "airspace_limits_documented": all(bool(c["z_order_clip_limit"]) for c in data["candidates"]),
        "ime_documented": all(bool(c["ime_support"]) for c in data["candidates"]),
        "v1_macos_decided": "CAMetalLayer" in data["roadmap_decision"]["v1_macos"],
        "v2_desktop_decided": "DirectComposition" in data["roadmap_decision"]["v2_desktop"],
    }
    return summary


if __name__ == "__main__":
    print(json.dumps(summarize_matrix(), indent=2))
