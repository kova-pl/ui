#!/usr/bin/env python3
"""KOV-624 (UI F5): GTK3/X11 Regression Suite for Keyed Incremental Refresh & Fallback Routing."""

from __future__ import annotations

import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_dev_session.incremental_refresh_router import (  # noqa: E402
    IncrementalRefreshHost,
    SceneRevisionSpec,
    WidgetSpec,
)


def _make_widgets(btn_label: str, btn_color: str, prepend_badge: bool = False, line_offset: int = 0) -> list[WidgetSpec]:
    items: list[WidgetSpec] = []
    if prepend_badge:
        items.append(
            WidgetSpec(
                stable_key="key_promo_badge",
                widget_type="button",
                schema_version=1,
                label_or_placeholder="NEW PROMO",
                style_bg_hex="#335577",
                bounds={"x": 16.0, "y": 8.0, "width": 120.0, "height": 28.0},
                source_file="examples/f5.kova",
                source_line=5 + line_offset,
            )
        )
    items.extend(
        [
            WidgetSpec(
                stable_key="key_cta_btn",
                widget_type="button",
                schema_version=1,
                label_or_placeholder=btn_label,
                style_bg_hex=btn_color,
                bounds={"x": 16.0, "y": 44.0, "width": 180.0, "height": 38.0},
                source_file="examples/f5.kova",
                source_line=15 + line_offset,
            ),
            WidgetSpec(
                stable_key="key_note_input",
                widget_type="textbox",
                schema_version=1,
                label_or_placeholder="Order Note",
                style_bg_hex="#222222",
                bounds={"x": 16.0, "y": 92.0, "width": 240.0, "height": 34.0},
                source_file="examples/f5.kova",
                source_line=25 + line_offset,
            ),
            WidgetSpec(
                stable_key="key_total_banner",
                widget_type="summary_banner",
                schema_version=1,
                label_or_placeholder="",
                style_bg_hex="#111111",
                bounds={"x": 16.0, "y": 140.0, "width": 280.0, "height": 30.0},
                source_file="examples/f5.kova",
                source_line=35 + line_offset,
            ),
        ]
    )
    return items


def main() -> int:
    checks = 0
    spec_v1 = SceneRevisionSpec(
        build_identity="bld_f5_e1",
        source_revision="b5a9dc8_1",
        code_epoch=1,
        edit_kind="copy_or_style",
        state_schema_version=1,
        initializer_seed={"qty": 3, "unit_price": 20, "draft": ""},
        widgets=_make_widgets("Checkout", "#1E66F5"),
        derived_fn=lambda st: f"Total: {st['qty'] * st['unit_price']} USD",
    )

    host = IncrementalRefreshHost("wt_f5_test", spec_v1, uir05_function_patch_approved=False)
    try:
        # User types text, sets selection (2, 9), and scrolls viewport to y=72.0
        host.set_user_text_and_selection("key_note_input", "keep-my-selection", 2, 9)
        host.input_adapter.set_scroll(host.target_id, 0.0, 72.0)
        orig_input_bid = host.live_widgets_by_key["key_note_input"].backend_node_id

        # 1. Copy & style edit updates ONLY `key_cta_btn` without touching textbox text, selection, or scroll!
        spec_v2_style = SceneRevisionSpec(
            build_identity="bld_f5_e2_style",
            source_revision="b5a9dc8_2",
            code_epoch=2,
            edit_kind="copy_or_style",
            state_schema_version=1,
            initializer_seed={"qty": 3, "unit_price": 20, "draft": ""},
            widgets=_make_widgets("Pay Fast", "#40A02B", line_offset=50),
            derived_fn=spec_v1.derived_fn,
        )
        r2 = host.apply_edit(spec_v2_style)
        assert r2["actual_strategy"] == "widget_incremental_patch"
        assert r2["state_reset"] is False
        assert r2["patched_keys"] == ["key_cta_btn"]
        assert r2["derived_recomputed"] is False
        inp_inst = host.live_widgets_by_key["key_note_input"]
        assert inp_inst.backend_node_id == orig_input_bid
        assert inp_inst.text_value == "keep-my-selection"
        assert inp_inst.selection_range == (2, 9)
        assert host.input_adapter._scroll_by_target[host.target_id] == (0.0, 72.0)
        checks += 8

        # 2. Structural edit prepending a new sibling at index 0 (shifting ALL array indices & line numbers!)
        #    matches by stable_key (NOT index!) and preserves `key_note_input` text, selection, and scroll!
        spec_v3_struct = SceneRevisionSpec(
            build_identity="bld_f5_e3_struct",
            source_revision="b5a9dc8_3",
            code_epoch=3,
            edit_kind="structure_keyed",
            state_schema_version=1,
            initializer_seed={"qty": 3, "unit_price": 20, "draft": ""},
            widgets=_make_widgets("Pay Fast", "#40A02B", prepend_badge=True, line_offset=120),
            derived_fn=spec_v1.derived_fn,
        )
        r3 = host.apply_edit(spec_v3_struct)
        assert r3["actual_strategy"] == "widget_incremental_patch"
        assert r3["mounted_keys"] == ["key_promo_badge"]
        assert "key_note_input" in r3["reused_keys"]
        assert host.live_widgets_by_key["key_note_input"].text_value == "keep-my-selection"
        assert host.live_widgets_by_key["key_note_input"].selection_range == (2, 9)
        checks += 5

        # 3. Unapproved dynamic ABI function hot-patching is strictly blocked by ADR-UIR-10 (UIR-05 absent)
        spec_bad_fn_patch = SceneRevisionSpec(
            build_identity="bld_f5_e4_unapproved_fn",
            source_revision="b5a9dc8_4",
            code_epoch=4,
            edit_kind="callback_or_derived_fn",
            state_schema_version=1,
            initializer_seed={"qty": 3, "unit_price": 20, "draft": ""},
            widgets=spec_v3_struct.widgets,
            derived_fn=lambda st: "SHOULD_NOT_RUN",
            request_dynamic_function_patch=True,
        )
        r_blocked = host.apply_edit(spec_bad_fn_patch)
        assert r_blocked["status"] == "rejected_unapproved_function_patch"
        assert host.active_spec.build_identity == "bld_f5_e3_struct"
        checks += 2

        # 4. Conservative callback / derived-function update invalidates derived cache & triggers UI recomputation!
        spec_v5_fn = SceneRevisionSpec(
            build_identity="bld_f5_e5_fn_discount",
            source_revision="b5a9dc8_5",
            code_epoch=5,
            edit_kind="callback_or_derived_fn",
            state_schema_version=1,
            initializer_seed={"qty": 3, "unit_price": 20, "draft": ""},
            widgets=spec_v3_struct.widgets,
            derived_fn=lambda st: f"Discounted Total: {st['qty'] * st['unit_price'] - 10} USD",
        )
        r5 = host.apply_edit(spec_v5_fn)
        assert r5["actual_strategy"] == "page_rebuild_preserve_model_recompute_derived"
        assert r5["derived_recomputed"] is True
        assert r5["state_reset"] is False
        assert host.live_widgets_by_key["key_total_banner"].label == "Discounted Total: 50 USD"
        assert host.live_widgets_by_key["key_note_input"].text_value == "keep-my-selection"
        # Connected to FrameObservationBarrier (KOV-617)
        b_wait = host.barrier.wait_for_barrier(wait_mode="exact_build", build_identity="bld_f5_e5_fn_discount", timeout_ms=300.0)
        assert b_wait["status"] == "ok" and b_wait["code_epoch"] == 5
        checks += 6

        # 5. StateSchema / initializer change triggers explicit clean_reset_rebuild (`state_reset=True`)
        #    followed by independent clean cold-start parity verification!
        spec_v6_schema2 = SceneRevisionSpec(
            build_identity="bld_f5_e6_schema2",
            source_revision="b5a9dc8_6",
            code_epoch=6,
            edit_kind="state_schema_change",
            state_schema_version=2,
            initializer_seed={"qty": 5, "unit_price": 30, "currency": "SGD", "draft": "seed-v2"},
            widgets=spec_v3_struct.widgets,
            derived_fn=lambda st: f"Schema2: {st['qty'] * st['unit_price']} {st['currency']}",
        )
        r6 = host.apply_edit(spec_v6_schema2)
        assert r6["actual_strategy"] == "clean_reset_rebuild"
        assert r6["state_reset"] is True
        assert host.live_widgets_by_key["key_total_banner"].label == "Schema2: 150 SGD"
        assert host.live_widgets_by_key["key_note_input"].text_value == "seed-v2"

        cold = host.verify_clean_cold_start(spec_v6_schema2)
        assert cold["cold_start_ok"] is True
        assert cold["summary_banner"] == "Schema2: 150 SGD"
        assert cold["png_sha256"] == r6["png_sha256"]
        checks += 7

        print(f"test_incremental_refresh: {checks} checks PASS")
        return 0
    finally:
        host.close()


if __name__ == "__main__":
    raise SystemExit(main())
