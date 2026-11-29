#!/usr/bin/env python3
"""Self-contained conformance tests for text/editing-model."""

from __future__ import annotations

import json
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "text" / "editing-model"))

import editing_model.graphemes as grapheme_module
from editing_model.unicode_properties import bidi_class

from editing_model import (
    Affinity,
    BidiLine,
    BidiRun,
    CaretStop,
    ClusterBoundaryError,
    CompositionError,
    EditingModel,
    EditingModelError,
    OffsetUnit,
    Selection,
    SelectionError,
    TextField,
    TextMetrics,
    UNICODE_VERSION,
    apply_l1_levels,
    grapheme_boundaries,
    grapheme_index_at,
    host_offset_unit,
    is_grapheme_boundary,
    levels_from_runs,
    next_grapheme_boundary,
    previous_grapheme_boundary,
    reorder_levels,
    resolve_paragraph_level,
    resolve_strong_levels,
    runs_from_levels,
    split_graphemes,
)


FIXTURE_PATH = (
    ROOT / "contracts" / "host-semantics" / "fixtures" / "scenarios"
    / "text-position.v1.json"
)


def load_fixture():
    return json.loads(FIXTURE_PATH.read_text(encoding="utf-8"))


def selection(value):
    return Selection(anchor=value["anchor"], focus=value["focus"])


def state_comparison(actual, expected):
    return all(actual.get(key) == value for key, value in expected.items())


class FixtureParityTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.fixture = load_fixture()
        cls.cases = {case["id"]: case for case in cls.fixture["cases"]}

    def test_fixture_metadata_and_case_inventory(self):
        self.assertEqual(
            self.fixture["schema"], "kovar.ui.host-semantics.scenario.v1"
        )
        self.assertEqual(self.fixture["contract"], "kovar.ui.host-semantics.v1")
        self.assertEqual(self.fixture["domain"], "text-position")
        self.assertEqual(len(self.cases), len(self.fixture["cases"]))
        self.assertEqual(
            [case["kind"] for case in self.fixture["cases"]],
            ["graphemes", "bidi", "bidi", "ime", "ime", "ime", "ime", "ime"],
        )

    def test_grapheme_fixture_parity(self):
        case = self.cases["text.grapheme_offsets"]
        graphemes = split_graphemes(case["text"])
        self.assertEqual(list(graphemes), case["graphemes"])
        self.assertEqual("".join(graphemes), case["text"])

        metrics = TextMetrics.from_text(case["text"])
        self.assertEqual(metrics.graphemes, tuple(case["graphemes"]))
        self.assertEqual(
            metrics.boundaries(OffsetUnit.UTF8),
            tuple(case["native_offsets"]["utf8"]),
        )
        self.assertEqual(
            metrics.boundaries(OffsetUnit.UTF16),
            tuple(case["native_offsets"]["utf16"]),
        )
        self.assertEqual(
            metrics.boundaries(OffsetUnit.UNICODE_SCALAR),
            tuple(case["native_offsets"]["unicode_scalar"]),
        )
        self.assertEqual(
            metrics.grapheme_count, case["expect"]["grapheme_count"]
        )
        self.assertEqual(metrics.utf8_length, case["expect"]["utf8_length"])
        self.assertEqual(metrics.utf16_length, case["expect"]["utf16_length"])
        self.assertEqual(
            metrics.scalar_count, case["expect"]["unicode_scalar_count"]
        )

        for item in case["selections"]:
            start = item["graphemes"]["start"]
            end = item["graphemes"]["end"]
            for unit in (
                OffsetUnit.UTF8,
                OffsetUnit.UTF16,
                OffsetUnit.UNICODE_SCALAR,
            ):
                expected = item["native_offsets"][unit.value]
                self.assertEqual(metrics.range_to_native(start, end, unit), expected)
                self.assertEqual(
                    metrics.from_native(expected[0], unit),
                    start,
                )
                self.assertEqual(
                    metrics.from_native(expected[1], unit),
                    end,
                )

    def test_bidi_fixture_parity(self):
        for case_id in (
            "text.bidi_visual_caret",
            "text.bidi_even_levels_and_disjoint_selection",
        ):
            with self.subTest(case=case_id):
                case = self.cases[case_id]
                self.assertEqual(
                    list(split_graphemes(case["text"])), case["graphemes"]
                )
                expected_base = 0 if case["paragraph_direction"] == "ltr" else 1
                base, levels = resolve_strong_levels(
                    case["text"], case["paragraph_direction"]
                )
                self.assertEqual(base, expected_base)
                self.assertEqual(
                    levels, levels_from_runs(len(case["graphemes"]), case["runs"])
                )
                line = BidiLine(
                    len(case["graphemes"]),
                    case["runs"],
                    base,
                    case["caret_stops"],
                )
                self.assertEqual(
                    [run.to_json() for run in line.runs], case["runs"]
                )
                self.assertEqual(
                    list(line.visual_order), case["visual_order"]
                )
                self.assertEqual(
                    [stop.to_json() for stop in line.caret_stops],
                    case["caret_stops"],
                )
                self.assertEqual(
                    line.logical_to_visual_non_monotonic,
                    case["expect"]["logical_to_visual_non_monotonic"],
                )

                for query in case["queries"]:
                    stop = line.caret_stop(
                        query["logical_offset"], query["affinity"]
                    )
                    self.assertEqual(stop.visual_index, query["visual_index"])
                    self.assertEqual(stop.x, query["x"])

                for selected in case["selections"]:
                    logical = selected["logical"]
                    self.assertEqual(
                        line.selection_json((logical["start"], logical["end"])),
                        selected["rects"],
                    )

                for move in case["arrow_right"]:
                    source = line.caret_stop(
                        move["from"]["logical_offset"],
                        move["from"]["affinity"],
                    )
                    target = line.move_right(source)
                    self.assertIsNotNone(target)
                    self.assertEqual(target.to_json(), move["to"])

                metrics = TextMetrics.from_text(case["text"])
                self.assertEqual(
                    metrics.boundaries(OffsetUnit.UTF8),
                    tuple(case["native_offsets"]["utf8"]),
                )
                self.assertEqual(
                    metrics.boundaries(OffsetUnit.UTF16),
                    tuple(case["native_offsets"]["utf16"]),
                )
                self.assertEqual(
                    metrics.boundaries(OffsetUnit.UNICODE_SCALAR),
                    tuple(case["native_offsets"]["unicode_scalar"]),
                )

    def test_ime_fixture_parity(self):
        for case_id in (
            "text.ime_chinese_commit",
            "text.ime_japanese_cancel",
            "text.ime_korean_replace_selection",
            "text.ime_agent_coexistence",
            "text.ime_combining_mark_commit",
        ):
            with self.subTest(case=case_id):
                case = self.cases[case_id]
                field = TextField(
                    case["field"],
                    case["initial"]["text"],
                    selection(case["initial"]["selection"]),
                )
                model = EditingModel(
                    {
                        case["field"]: field,
                        "agent-field": TextField("agent-field", ""),
                    }
                )
                commits = 0
                for index, event in enumerate(case["events"]):
                    operation = event["op"]
                    if operation == "start":
                        field.ime_start(
                            selection=selection(event["selection"]),
                            preedit=event.get("preedit", ""),
                            composition_selection=selection(
                                event.get(
                                    "composition_selection",
                                    {"anchor": 0, "focus": 0},
                                )
                            ),
                        )
                    elif operation == "update":
                        field.ime_update(
                            event["preedit"],
                            selection(event["composition_selection"]),
                        )
                    elif operation == "commit":
                        before_changes = len(field.changes)
                        change = field.ime_commit(event["text"])
                        commits += 1
                        self.assertEqual(change.kind, "ime_commit")
                        self.assertEqual(len(field.changes), before_changes + 1)
                    elif operation == "cancel":
                        text_before = field.text
                        field.ime_cancel()
                        self.assertEqual(field.text, text_before)
                    elif operation == "agent_set_value":
                        composition = field.composition
                        model.agent_set_value(event["field"], event["value"])
                        self.assertEqual(field.composition, composition)
                    else:
                        self.fail(f"unexpected IME operation {operation}")

                    actual = field.state_json()
                    self.assertTrue(
                        state_comparison(actual, event["expect"]),
                        f"{case_id}.events[{index}]: {actual} != {event['expect']}",
                    )
                    metrics = TextMetrics.from_text(field.text)
                    for unit in (
                        OffsetUnit.UTF8,
                        OffsetUnit.UTF16,
                        OffsetUnit.UNICODE_SCALAR,
                    ):
                        native = metrics.selection_to_native(field.selection, unit)
                        self.assertEqual(
                            metrics.selection_from_native(native, unit),
                            field.selection,
                        )

                self.assertEqual(field.state_json(), case["expect"])
                self.assertEqual(
                    sum(change.kind == "ime_commit" for change in field.changes),
                    commits,
                )
                self.assertEqual(
                    commits,
                    sum(event["op"] == "commit" for event in case["events"]),
                )


class GraphemeTests(unittest.TestCase):
    def test_unicode_version_is_pinned(self):
        self.assertEqual(UNICODE_VERSION, "16.0.0")

    def test_uax29_cluster_examples(self):
        cases = {
            "\r\n": ["\r\n"],
            "A\r\nB": ["A", "\r\n", "B"],
            "e\u0301": ["e\u0301"],
            "\u0301": ["\u0301"],
            "\u1100\u1161\u11a8": ["\u1100\u1161\u11a8"],
            "\uac01": ["\uac01"],
            "\u1100\u1161\u11a8\uac01": ["\u1100\u1161\u11a8", "\uac01"],
            "🇨🇳": ["🇨🇳"],
            "🇨🇳🇺🇸🇫": ["🇨🇳", "🇺🇸", "🇫"],
            "👩🏽\u200d💻": ["👩🏽\u200d💻"],
            "👨\u200d👩\u200d👧\u200d👦": ["👨\u200d👩\u200d👧\u200d👦"],
            "🏳️\u200d🌈": ["🏳️\u200d🌈"],
            "क्\u200dष": ["क्\u200dष"],
            "क\u093e": ["क\u093e"],
            "\u06001": ["\u06001"],
        }
        for text, expected in cases.items():
            with self.subTest(text=[f"U+{ord(char):04X}" for char in text]):
                self.assertEqual(list(split_graphemes(text)), expected)

    def test_cursor_boundaries_and_scalar_offsets(self):
        text = "e\u0301x🇨🇳"
        self.assertEqual(grapheme_boundaries(text), (0, 2, 3, 5))
        self.assertTrue(is_grapheme_boundary(text, 0))
        self.assertTrue(is_grapheme_boundary(text, 2))
        self.assertFalse(is_grapheme_boundary(text, 1))
        self.assertEqual(next_grapheme_boundary(text, 0), 2)
        self.assertEqual(next_grapheme_boundary(text, 2), 3)
        self.assertEqual(next_grapheme_boundary(text, 5), 5)
        self.assertEqual(previous_grapheme_boundary(text, 5), 3)
        self.assertEqual(previous_grapheme_boundary(text, 3), 2)
        self.assertEqual(previous_grapheme_boundary(text, 0), 0)
        self.assertEqual(grapheme_index_at(text, 3), 2)
        with self.assertRaises(ClusterBoundaryError):
            next_grapheme_boundary(text, 1)
        with self.assertRaises(ClusterBoundaryError):
            grapheme_index_at(text, 4)

    def test_lone_surrogate_is_rejected(self):
        with self.assertRaises(ValueError):
            split_graphemes("\ud800")
        with self.assertRaises(ValueError):
            TextMetrics.from_text("A\udc00B")

    def test_regional_indicator_segmentation_scans_forward(self):
        text = "🇨" * 1000
        original = grapheme_module.grapheme_cluster_break
        calls = 0

        def counted(codepoint):
            nonlocal calls
            calls += 1
            return original(codepoint)

        grapheme_module.grapheme_cluster_break = counted
        try:
            clusters = grapheme_module.split_graphemes(text)
        finally:
            grapheme_module.grapheme_cluster_break = original

        self.assertEqual(len(clusters), 500)
        self.assertLess(calls, len(text) * 10)


class OffsetTests(unittest.TestCase):
    def test_every_boundary_round_trips_in_every_unit(self):
        text = "A👩🏽\u200d💻e\u0301🇨🇳\U00020000"
        metrics = TextMetrics.from_text(text)
        for unit in (
            OffsetUnit.UTF8,
            OffsetUnit.UTF16,
            OffsetUnit.UNICODE_SCALAR,
            OffsetUnit.GRAPHEME,
        ):
            for index in range(metrics.grapheme_count + 1):
                native = metrics.to_native(index, unit)
                self.assertEqual(metrics.from_native(native, unit), index)
            self.assertEqual(
                len(metrics.boundaries(unit)), metrics.grapheme_count + 1
            )

    def test_selection_conversion_round_trips(self):
        metrics = TextMetrics.from_text("A😀e\u0301")
        selection_value = Selection(1, 3)
        for unit in (
            OffsetUnit.UTF8,
            OffsetUnit.UTF16,
            OffsetUnit.UNICODE_SCALAR,
        ):
            native = metrics.selection_to_native(selection_value, unit)
            self.assertEqual(
                metrics.selection_from_native(native, unit), selection_value
            )

    def test_interior_utf8_offset_is_rejected(self):
        metrics = TextMetrics.from_text("é")
        self.assertEqual(metrics.boundaries(OffsetUnit.UTF8), (0, 2))
        with self.assertRaises(ClusterBoundaryError):
            metrics.from_native(1, OffsetUnit.UTF8)

    def test_interior_utf16_surrogate_offset_is_rejected(self):
        metrics = TextMetrics.from_text("A😀B")
        self.assertEqual(metrics.boundaries(OffsetUnit.UTF16), (0, 1, 3, 4))
        with self.assertRaises(ClusterBoundaryError):
            metrics.from_native(2, OffsetUnit.UTF16)
        self.assertEqual(metrics.from_native(3, OffsetUnit.UTF16), 2)

    def test_out_of_range_and_wrong_type_are_rejected(self):
        metrics = TextMetrics.from_text("abc")
        for value in (-1, 4, True, 1.0):
            with self.subTest(value=value):
                with self.assertRaises(ClusterBoundaryError):
                    metrics.from_native(value, OffsetUnit.UTF8)
        with self.assertRaises(ClusterBoundaryError):
            metrics.to_native(4, OffsetUnit.UTF8)

    def test_host_units(self):
        self.assertEqual(host_offset_unit("linux"), OffsetUnit.UNICODE_SCALAR)
        for host in ("macos", "windows", "ios", "android"):
            self.assertEqual(host_offset_unit(host), OffsetUnit.UTF16)
        with self.assertRaises(KeyError):
            host_offset_unit("unknown")

    def test_empty_text(self):
        metrics = TextMetrics.from_text("")
        self.assertEqual(metrics.grapheme_count, 0)
        self.assertEqual(metrics.boundaries(OffsetUnit.UTF8), (0,))
        self.assertEqual(metrics.range_to_native(0, 0, OffsetUnit.UTF16), [0, 0])


class BidiTests(unittest.TestCase):
    @staticmethod
    def basic_line(levels, runs=None, stops=None, base=None):
        count = len(levels)
        if runs is None:
            runs = runs_from_levels(levels)
        if base is None:
            base = 1 if any(level % 2 for level in levels) else 0
        if stops is None:
            stops = [
                CaretStop(index, index, index * 10, Affinity.DOWNSTREAM)
                for index in range(count + 1)
            ]
        return BidiLine(count, runs, base, stops)

    def test_l2_reordering_with_deep_levels(self):
        self.assertEqual(
            reorder_levels([0, 1, 2, 1, 0]), (0, 3, 2, 1, 4)
        )
        self.assertEqual(
            reorder_levels([1, 2, 1]), (2, 1, 0)
        )
        self.assertEqual(reorder_levels([0, 0, 0]), (0, 1, 2))
        self.assertEqual(reorder_levels([]), ())

    def test_run_partition_round_trip(self):
        levels = (0, 0, 1, 2, 2, 1)
        runs = runs_from_levels(levels)
        self.assertEqual(
            [run.to_json() for run in runs],
            [
                {"start": 0, "end": 2, "level": 0, "direction": "ltr"},
                {"start": 2, "end": 3, "level": 1, "direction": "rtl"},
                {"start": 3, "end": 5, "level": 2, "direction": "ltr"},
                {"start": 5, "end": 6, "level": 1, "direction": "rtl"},
            ],
        )
        self.assertEqual(levels_from_runs(6, runs), levels)

    def test_l1_resets_separators_and_trailing_whitespace(self):
        graphemes = ["A", " ", " ", "\n"]
        classes = ["L", "WS", "WS", "B"]
        self.assertEqual(
            apply_l1_levels(graphemes, [0, 1, 1, 1], 0, classes=classes),
            (0, 0, 0, 0),
        )
        self.assertEqual(
            apply_l1_levels(
                ["A", " ", "\u2028", "B"],
                [0, 1, 1, 1],
                0,
                classes=["L", "WS", "S", "L"],
            ),
            (0, 0, 0, 1),
        )
        self.assertEqual(
            apply_l1_levels(
                ["A", " ", " "],
                [0, 1, 1],
                0,
                line_end=True,
                classes=["L", "WS", "WS"],
            ),
            (0, 0, 0),
        )
        self.assertEqual(
            apply_l1_levels(
                ["A", " ", " "],
                [0, 1, 1],
                0,
                line_end=False,
                classes=["L", "WS", "WS"],
            ),
            (0, 1, 1),
        )
        self.assertEqual(
            apply_l1_levels(
                ["A", " ", "\u2069"],
                [0, 1, 1],
                0,
                classes=["L", "WS", "PDI"],
            ),
            (0, 0, 0),
        )
        self.assertEqual(
            apply_l1_levels(
                ["A", " ", "\u2069", "\u2028"],
                [0, 1, 1, 1],
                0,
                classes=["L", "WS", "PDI", "B"],
            ),
            (0, 0, 0, 0),
        )
        self.assertEqual(
            apply_l1_levels(
                ["A", "\u2067"],
                [0, 1],
                0,
                classes=["L", "RLI"],
            ),
            (0, 0),
        )

    def test_strong_levels_and_paragraph_resolution(self):
        base, levels = resolve_strong_levels("AאבB")
        self.assertEqual((base, levels), (0, (0, 1, 1, 0)))
        base, levels = resolve_strong_levels("אABב")
        self.assertEqual((base, levels), (1, (1, 2, 2, 1)))
        self.assertEqual(resolve_paragraph_level("123 א"), 1)
        self.assertEqual(resolve_paragraph_level("123 A"), 0)
        self.assertEqual(resolve_paragraph_level("123", "rtl"), 1)
        self.assertEqual(resolve_paragraph_level("\u2067א\u2069A"), 0)
        self.assertEqual(resolve_paragraph_level("\u2067א\u2069", "rtl"), 1)
        self.assertEqual(resolve_paragraph_level("\u2067א", "ltr"), 0)
        with self.assertRaises(EditingModelError):
            resolve_strong_levels("A1")

    def test_unicode_bidi_class_range_defaults(self):
        for codepoint, expected in (
            (0x0378, "L"),
            (0x0590, "R"),
            (0x0591, "NSM"),
            (0x0600, "AN"),
            (0x070E, "AL"),
            (0x20C1, "ET"),
            (0x10D90, "R"),
        ):
            with self.subTest(codepoint=f"U+{codepoint:04X}"):
                self.assertEqual(bidi_class(codepoint), expected)

        self.assertEqual(resolve_paragraph_level("\u0590A"), 1)
        self.assertEqual(resolve_strong_levels("\u070EA"), (1, (1, 2)))

    def test_l1_classes_are_applied_before_reordering(self):
        stops = [
            CaretStop(index, index, index * 10, Affinity.DOWNSTREAM)
            for index in range(4)
        ]
        line = BidiLine(
            3,
            runs_from_levels([0, 1, 1]),
            0,
            stops,
            bidi_classes=["L", "R", "WS"],
        )
        self.assertEqual(line.resolved_levels, (0, 1, 1))
        self.assertEqual(line.levels, (0, 1, 0))
        self.assertEqual(line.visual_order, (0, 1, 2))
        self.assertEqual(
            line.selection_json((0, 3)),
            [{"line": 0, "x": 0, "width": 30}],
        )
        alias_line = BidiLine(
            3,
            runs_from_levels([0, 1, 1]),
            0,
            stops,
            classes=["L", "R", "WS"],
        )
        self.assertEqual(alias_line.levels, (0, 1, 0))
        self.assertEqual(alias_line.visual_order, (0, 1, 2))

    def test_l1_resets_whitespace_before_retained_boundary_neutral(self):
        for classes, levels in (
            (["L", "R", "WS", "BN"], [0, 1, 1, 1]),
            (["L", "R", "WS", "BN", "S", "L"], [0, 1, 1, 1, 1, 0]),
        ):
            with self.subTest(classes=classes):
                count = len(classes)
                stops = [
                    CaretStop(index, index, index * 10, Affinity.DOWNSTREAM)
                    for index in range(count + 1)
                ]
                line = BidiLine(
                    count, runs_from_levels(levels), 0, stops, bidi_classes=classes
                )

                self.assertEqual(line.levels, (0, 1) + (0,) * (count - 2))
                self.assertEqual(line.visual_order, tuple(range(count)))

    def test_visual_selection_rectangles_are_contiguous(self):
        line = self.basic_line([0, 1, 1, 0])
        self.assertEqual(line.visual_order, (0, 2, 1, 3))
        self.assertEqual(
            line.selection_json((1, 3)), [{"line": 0, "x": 10, "width": 20}]
        )
        self.assertEqual(
            line.selection_json((0, 2)),
            [
                {"line": 0, "x": 0, "width": 10},
                {"line": 0, "x": 20, "width": 10},
            ],
        )
        self.assertEqual(line.selection_json((2, 2)), [])

    def test_caret_affinity_aliases_and_queries(self):
        stops = [
            CaretStop(0, 0, 0, "downstream"),
            CaretStop(1, 1, 10, "downstream"),
            CaretStop(2, 1, 10, "upstream"),
            CaretStop(3, 2, 20, "downstream"),
        ]
        line = BidiLine(2, [BidiRun(0, 1, 0), BidiRun(1, 2, 1)], 0, stops)
        self.assertEqual(
            line.caret_stop(1, "leading").affinity, Affinity.UPSTREAM
        )
        self.assertEqual(
            line.caret_stop(1, "trailing").x, 10
        )
        self.assertEqual(len(line.stops_for(1)), 2)
        with self.assertRaises(EditingModelError):
            line.caret_stop(2, "upstream")

    def test_zero_width_grapheme_preserves_coincident_edges(self):
        line = BidiLine(
            1,
            [BidiRun(0, 1, 0)],
            0,
            [
                CaretStop(0, 0, 0, "downstream"),
                CaretStop(1, 1, 0, "downstream"),
            ],
        )
        self.assertEqual(line.visual_order, (0,))
        self.assertEqual(
            line.selection_json((0, 1)),
            [{"line": 0, "x": 0, "width": 0}],
        )

    def test_mixed_direction_zero_width_grapheme_preserves_coincident_edges(self):
        stops = [
            CaretStop(0, 0, 0, "downstream"),
            CaretStop(1, 1, 0, "downstream"),
            CaretStop(2, 2, 10, "upstream"),
            CaretStop(3, 3, 10, "upstream"),
            CaretStop(4, 2, 20, "downstream"),
            CaretStop(5, 3, 20, "downstream"),
            CaretStop(6, 4, 30, "upstream"),
        ]
        line = self.basic_line([0, 0, 1, 0], stops=stops, base=0)

        for logical, (x, width) in enumerate([(0, 0), (0, 10), (10, 10), (20, 10)]):
            with self.subTest(logical=logical):
                self.assertEqual(
                    line.selection_json((logical, logical + 1)),
                    [{"line": 0, "x": x, "width": width}],
                )

    def test_mixed_direction_zero_width_with_single_affinity_stops(self):
        for levels, affinity, stops_by_x, spans in (
            ([0, 1], "downstream", [(0, 0), (2, 0), (1, 10)], [(0, 0), (0, 10)]),
            (
                [0, 0, 1],
                "downstream",
                [(0, 5), (1, 15), (3, 15), (2, 25)],
                [(5, 10), (15, 0), (15, 10)],
            ),
            (
                [1, 0, 0],
                "upstream",
                [(1, 5), (0, 15), (2, 25), (3, 25)],
                [(5, 10), (15, 10), (25, 0)],
            ),
        ):
            with self.subTest(levels=levels, affinity=affinity):
                stops = [
                    CaretStop(index, offset, x, affinity)
                    for index, (offset, x) in enumerate(stops_by_x)
                ]
                line = self.basic_line(levels, stops=stops, base=0)
                for logical, (x, width) in enumerate(spans):
                    self.assertEqual(
                        line.selection_json((logical, logical + 1)),
                        [{"line": 0, "x": x, "width": width}],
                    )

    def test_arrow_movement_walks_visual_stops(self):
        stops = [
            CaretStop(0, 0, 0, "downstream"),
            CaretStop(1, 1, 10, "downstream"),
            CaretStop(2, 2, 20, "downstream"),
            CaretStop(3, 1, 30, "upstream"),
            CaretStop(4, 3, 30, "downstream"),
            CaretStop(5, 4, 40, "downstream"),
        ]
        line = BidiLine(
            4, [BidiRun(0, 1, 0), BidiRun(1, 3, 1), BidiRun(3, 4, 0)], 0, stops
        )
        current = line.caret_stop(0, "downstream")
        visited = [current.visual_index]
        while True:
            current = line.move_right(current)
            if current is None:
                break
            visited.append(current.visual_index)
        self.assertEqual(visited, [0, 1, 2, 4, 5])
        self.assertIsNone(
            line.move_right(line.caret_stop(4, "downstream"))
        )
        self.assertEqual(
            line.move_left(line.caret_stop(3, "downstream")).visual_index, 2
        )

    def test_invalid_runs_and_stops_are_rejected(self):
        with self.assertRaises(EditingModelError):
            levels_from_runs(3, [BidiRun(0, 2, 0)])
        with self.assertRaises(EditingModelError):
            levels_from_runs(3, [BidiRun(1, 3, 0)])
        with self.assertRaises(EditingModelError):
            BidiRun(0, 1, 126)
        with self.assertRaises(EditingModelError):
            BidiRun.from_json(
                {"start": 0, "end": 1, "level": 0, "direction": "rtl"}
            )
        duplicate = [
            CaretStop(0, 0, 0, "downstream"),
            CaretStop(1, 1, 10, "downstream"),
            CaretStop(2, 1, 20, "downstream"),
        ]
        with self.assertRaises(EditingModelError):
            BidiLine(1, [BidiRun(0, 1, 0)], 0, duplicate)
        missing = [
            CaretStop(0, 0, 0, "downstream"),
            CaretStop(1, 0, 10, "upstream"),
        ]
        with self.assertRaises(EditingModelError):
            BidiLine(1, [BidiRun(0, 1, 0)], 0, missing)


class ImeAndUndoTests(unittest.TestCase):
    def test_insert_maps_interior_endpoint_to_cluster_end(self):
        field = TextField("field", "\u0301", Selection(0, 0))
        change = field.insert("a")
        self.assertEqual(field.text, "a\u0301")
        self.assertEqual(change.selection, Selection(1, 1))
        field.insert("b")
        self.assertEqual(field.text, "a\u0301b")

    def test_lifecycle_errors_do_not_mutate(self):
        field = TextField("field", "abc", Selection(1, 1))
        with self.assertRaises(CompositionError):
            field.ime_update("x", Selection(0, 0))
        with self.assertRaises(CompositionError):
            field.ime_commit("x")
        with self.assertRaises(CompositionError):
            field.ime_cancel()

        field.ime_start(preedit="a", composition_selection=Selection(1, 1))
        snapshot = (field.state_json(), field.revision, len(field.changes))
        with self.assertRaises(CompositionError):
            field.ime_start(preedit="b")
        self.assertEqual(
            (field.state_json(), field.revision, len(field.changes)), snapshot
        )

    def test_invalid_cluster_boundaries_are_atomic(self):
        field = TextField("field", "abc", Selection(1, 1))
        with self.assertRaises(SelectionError):
            field.ime_start(
                preedit="に", composition_selection=Selection(2, 2)
            )
        self.assertIsNone(field.composition)
        self.assertEqual(field.selection, Selection(1, 1))

        field.ime_start(
            preedit="に", composition_selection=Selection(1, 1)
        )
        snapshot = field.state_json()
        with self.assertRaises(SelectionError):
            field.ime_update("x", Selection(2, 2))
        self.assertEqual(field.state_json(), snapshot)

    def test_commit_resegments_merged_cluster(self):
        field = TextField("field", "e", Selection(1, 1))
        field.ime_start()
        change = field.ime_commit("\u0301")
        self.assertEqual(field.text, "e\u0301")
        self.assertEqual(field.grapheme_count, 1)
        self.assertEqual(field.selection, Selection(1, 1))
        self.assertEqual(change.kind, "ime_commit")
        self.assertIsNone(field.composition)

    def test_commit_maps_interior_endpoint_to_cluster_end(self):
        field = TextField("field", "👩💻", Selection(1, 1))
        field.ime_start()
        change = field.ime_commit("\u200d")
        self.assertEqual(field.text, "👩\u200d💻")
        self.assertEqual(field.grapheme_count, 1)
        self.assertEqual(field.selection, Selection(1, 1))
        self.assertEqual(change.kind, "ime_commit")
        self.assertIsNone(field.composition)

    def test_surrogate_pair_commit_advances_one_cluster(self):
        field = TextField("field", "A", Selection(1, 1))
        field.ime_start()
        field.ime_commit("😀")
        self.assertEqual(field.text, "A😀")
        self.assertEqual(field.selection, Selection(2, 2))
        native = field.metrics.selection_to_native(
            field.selection, OffsetUnit.UTF16
        )
        self.assertEqual(native, {"anchor": 3, "focus": 3})

    def test_direct_replacement_is_rejected_during_composition(self):
        field = TextField("field", "abc", Selection(1, 2))
        field.ime_start(preedit="か", composition_selection=Selection(1, 1))
        snapshot = (field.state_json(), field.revision, len(field.changes))
        for operation in (
            lambda: field.replace_selection("x"),
            lambda: field.set_value("x"),
            lambda: field.delete_backward(),
            lambda: field.insert("x"),
            lambda: field.undo(),
            lambda: field.redo(),
        ):
            with self.assertRaises(CompositionError):
                operation()
            self.assertEqual(
                (field.state_json(), field.revision, len(field.changes)), snapshot
            )

    def test_agent_other_field_and_focus_preserve_composition(self):
        project = TextField("project", "設定", Selection(2, 2))
        other = TextField("other", "old")
        model = EditingModel({"project": project, "other": other})
        project.ime_start(preedit="に", composition_selection=Selection(1, 1))
        model.agent_set_value("other", "Agent value")
        model.focus("other")
        self.assertEqual(project.composition.preedit, "に")
        project.ime_update("にほん", Selection(3, 3))
        self.assertEqual(project.composition.preedit, "にほん")
        with self.assertRaises(CompositionError):
            model.agent_set_value("project", "replacement")
        self.assertEqual(project.text, "設定")
        project.ime_commit("日本語")
        self.assertEqual(project.text, "設定日本語")

    def test_agent_write_preserves_focused_selection(self):
        selected = Selection(2, 0)
        field = TextField("field", "old", selected)
        model = EditingModel({"field": field})
        model.focus("field")

        change = model.agent_set_value("field", "new value")

        self.assertEqual(field.text, "new value")
        self.assertEqual(field.selection, selected)
        self.assertEqual(change.selection, selected)
        self.assertEqual(model.focused, "field")

    def test_agent_write_rejects_invalid_focused_selection(self):
        field = TextField("field", "old", Selection(0, 2))
        model = EditingModel({"field": field})
        model.focus("field")
        snapshot = field.state_json()

        with self.assertRaises(SelectionError):
            model.agent_set_value("field", "a\u0301")

        self.assertEqual(field.state_json(), snapshot)
        self.assertEqual(field.revision, 0)
        self.assertEqual(field.changes, ())
        self.assertFalse(field.can_undo)
        self.assertEqual(model.focused, "field")

    def test_cancel_restores_captured_selection_without_change(self):
        field = TextField("field", "設定", Selection(0, 2))
        field.ime_start(
            preedit="に", composition_selection=Selection(1, 1)
        )
        field.ime_update("にほん", Selection(3, 3))
        revision = field.revision
        field.ime_cancel()
        self.assertEqual(field.text, "設定")
        self.assertEqual(field.selection, Selection(0, 2))
        self.assertIsNone(field.composition)
        self.assertEqual(field.revision, revision)
        self.assertEqual(field.changes, ())

    def test_ime_commit_is_one_undo_transaction(self):
        field = TextField("field", "e", Selection(1, 1))
        field.ime_start()
        field.ime_commit("\u0301")
        self.assertEqual([change.kind for change in field.changes], ["ime_commit"])
        self.assertTrue(field.undo())
        self.assertEqual(field.text, "e")
        self.assertEqual(field.selection, Selection(1, 1))
        self.assertTrue(field.redo())
        self.assertEqual(field.text, "e\u0301")
        self.assertEqual(field.selection, Selection(1, 1))
        self.assertEqual(
            [change.kind for change in field.changes],
            ["ime_commit", "undo", "redo"],
        )

    def test_undo_redo_and_redo_invalidation(self):
        field = TextField("field", "abc", Selection(3, 3))
        field.insert("d")
        self.assertEqual(field.text, "abcd")
        self.assertTrue(field.undo())
        self.assertEqual(field.text, "abc")
        self.assertEqual(field.selection, Selection(3, 3))
        self.assertTrue(field.redo())
        self.assertEqual(field.text, "abcd")
        self.assertTrue(field.undo())
        field.move_to(0)
        field.insert("X")
        self.assertEqual(field.text, "Xabc")
        self.assertEqual(field.selection, Selection(1, 1))
        self.assertFalse(field.redo())
        self.assertFalse(field.can_redo)

    def test_undo_restores_non_collapsed_selection(self):
        field = TextField("field", "abc", Selection(0, 2))
        field.replace_selection("X")
        self.assertEqual(field.text, "Xc")
        self.assertEqual(field.selection, Selection(1, 1))
        self.assertTrue(field.undo())
        self.assertEqual(field.text, "abc")
        self.assertEqual(field.selection, Selection(0, 2))

    def test_delete_grapheme_cluster_is_one_transaction(self):
        field = TextField("field", "e\u0301x", Selection(1, 1))
        field.delete_backward()
        self.assertEqual(field.text, "x")
        self.assertEqual(field.selection, Selection(0, 0))
        self.assertEqual([change.kind for change in field.changes], ["delete"])
        self.assertTrue(field.undo())
        self.assertEqual(field.text, "e\u0301x")
        self.assertEqual(field.selection, Selection(1, 1))

    def test_cursor_movement_uses_grapheme_clusters(self):
        field = TextField("field", "A👩🏽\u200d💻e\u0301🇨🇳", Selection(0, 0))
        field.move_right()
        self.assertEqual(field.selection, Selection(1, 1))
        field.move_right()
        self.assertEqual(field.selection, Selection(2, 2))
        field.move_to_end()
        self.assertEqual(field.selection, Selection(4, 4))
        field.move_left()
        self.assertEqual(field.selection, Selection(3, 3))
        field.move_left(extend=True)
        self.assertEqual(field.selection, Selection(3, 2))

    def test_empty_commit_terminates_with_one_change_event(self):
        field = TextField("field", "abc", Selection(1, 1))
        field.ime_start()
        change = field.ime_commit("")
        self.assertEqual(field.text, "abc")
        self.assertEqual(field.selection, Selection(1, 1))
        self.assertIsNone(field.composition)
        self.assertEqual(change.kind, "ime_commit")
        self.assertEqual(len(field.changes), 1)


def run_suite():
    loader = unittest.defaultTestLoader
    suite = loader.loadTestsFromModule(sys.modules[__name__])
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    failed = len(result.failures) + len(result.errors)
    skipped = len(result.skipped)
    passed = result.testsRun - failed - skipped
    print(
        f"RESULT: {passed}/{result.testsRun} tests passed, "
        f"{failed} failed, {skipped} skipped"
    )
    if failed or skipped or passed != result.testsRun:
        return 1
    print("PASS: 100% fixture parity and adversarial coverage, 0 skipped")
    return 0


if __name__ == "__main__":
    raise SystemExit(run_suite())
