"""BiDi L1/L2 reordering, caret stops and visual selection projection."""

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
from typing import Iterable, Sequence

from .errors import EditingModelError, SelectionError
from .graphemes import split_graphemes
from .selection import Selection
from .unicode_properties import bidi_class, validate_scalar_text


class Affinity(str, Enum):
    """Caret affinity at a directional boundary."""

    UPSTREAM = "upstream"
    LEADING = "upstream"
    DOWNSTREAM = "downstream"
    TRAILING = "downstream"

    @classmethod
    def _missing_(cls, value):
        if value == "leading":
            return cls.UPSTREAM
        if value == "trailing":
            return cls.DOWNSTREAM
        return None


def _direction_for_level(level: int) -> str:
    return "rtl" if level % 2 else "ltr"


def _validated_levels(levels: Sequence[int]) -> tuple[int, ...]:
    result = []
    for level in levels:
        if (
            isinstance(level, bool)
            or not isinstance(level, int)
            or not 0 <= level <= 125
        ):
            raise EditingModelError("bidi levels must be integers in 0..125")
        result.append(level)
    return tuple(result)


@dataclass(frozen=True)
class BidiRun:
    start: int
    end: int
    level: int

    def __post_init__(self):
        if self.start < 0 or self.end <= self.start:
            raise EditingModelError("bidi run must have start >= 0 and end > start")
        if not 0 <= self.level <= 125:
            raise EditingModelError("bidi level must be in 0..125")

    @property
    def direction(self) -> str:
        return _direction_for_level(self.level)

    def to_json(self) -> dict[str, int | str]:
        return {
            "start": self.start,
            "end": self.end,
            "level": self.level,
            "direction": self.direction,
        }

    @classmethod
    def from_json(cls, value: dict) -> BidiRun:
        run = cls(start=value["start"], end=value["end"], level=value["level"])
        expected = value.get("direction")
        if expected is not None and expected != run.direction:
            raise EditingModelError(
                f"bidi run direction {expected!r} disagrees with level {run.level}"
            )
        return run


@dataclass(frozen=True)
class CaretStop:
    visual_index: int
    logical_offset: int
    x: int
    affinity: Affinity

    def __post_init__(self):
        if self.visual_index < 0:
            raise EditingModelError("caret visual index must be non-negative")
        if self.logical_offset < 0:
            raise EditingModelError("caret logical offset must be non-negative")
        if self.x < 0:
            raise EditingModelError("caret x must be non-negative")
        try:
            affinity = Affinity(self.affinity)
        except ValueError as error:
            raise EditingModelError(f"unknown caret affinity {self.affinity!r}") from error
        object.__setattr__(self, "affinity", affinity)

    def to_json(self) -> dict[str, int | str]:
        return {
            "visual_index": self.visual_index,
            "logical_offset": self.logical_offset,
            "x": self.x,
            "affinity": self.affinity.value,
        }

    @classmethod
    def from_json(cls, value: dict) -> CaretStop:
        return cls(
            visual_index=value["visual_index"],
            logical_offset=value["logical_offset"],
            x=value["x"],
            affinity=value["affinity"],
        )


@dataclass(frozen=True)
class Rect:
    line: int
    x: int
    width: int

    def to_json(self) -> dict[str, int]:
        return {"line": self.line, "x": self.x, "width": self.width}


def reorder_levels(levels: Sequence[int]) -> tuple[int, ...]:
    """Apply UAX #9 L2 to per-cluster embedding levels."""

    levels = _validated_levels(levels)
    order = list(range(len(levels)))
    lowest_odd = min((level for level in levels if level % 2), default=None)
    if lowest_odd is None:
        return tuple(order)
    highest = max(levels, default=0)
    for level in range(highest, lowest_odd - 1, -1):
        index = 0
        while index < len(order):
            if levels[order[index]] < level:
                index += 1
                continue
            end = index
            while end < len(order) and levels[order[end]] >= level:
                end += 1
            order[index:end] = reversed(order[index:end])
            index = end
    return tuple(order)


def levels_from_runs(
    grapheme_count: int, runs: Iterable[BidiRun | dict]
) -> tuple[int, ...]:
    """Expand a partitioned resolved run list into per-cluster levels."""

    levels: list[int] = []
    cursor = 0
    for raw_run in runs:
        run = raw_run if isinstance(raw_run, BidiRun) else BidiRun.from_json(raw_run)
        if run.start != cursor:
            raise EditingModelError(
                f"bidi runs must partition the line: expected {cursor}, got {run.start}"
            )
        levels.extend([run.level] * (run.end - run.start))
        cursor = run.end
    if cursor != grapheme_count:
        raise EditingModelError(
            f"bidi runs cover {cursor} clusters, expected {grapheme_count}"
        )
    return tuple(levels)


def runs_from_levels(levels: Sequence[int]) -> tuple[BidiRun, ...]:
    """Partition per-cluster levels into contiguous equal-level runs."""

    levels = _validated_levels(levels)
    if not levels:
        return ()
    runs = []
    start = 0
    for index in range(1, len(levels) + 1):
        if index == len(levels) or levels[index] != levels[start]:
            runs.append(BidiRun(start, index, levels[start]))
            start = index
    return tuple(runs)


_ISOLATE_INITIATORS = frozenset({"FSI", "LRI", "RLI"})
# UAX #9 §5.2 includes retained BN in the whitespace reset sequences.
_L1_RESETTABLE_CLASSES = frozenset({"WS", "FSI", "LRI", "RLI", "PDI", "BN"})


def _paragraph_base_level(text: str, fallback: str) -> int:
    isolate_depth = 0
    for character in text:
        value = bidi_class(ord(character))
        if value in _ISOLATE_INITIATORS:
            isolate_depth += 1
            continue
        if value == "PDI":
            if isolate_depth:
                isolate_depth -= 1
            continue
        if isolate_depth:
            continue
        if value == "L":
            return 0
        if value in {"R", "AL"}:
            return 1
    if fallback == "ltr":
        return 0
    if fallback == "rtl":
        return 1
    raise EditingModelError(f"unknown paragraph direction {fallback!r}")


def resolve_paragraph_level(text: str, fallback: str = "ltr") -> int:
    """Resolve P2/P3: first strong character, else the requested fallback."""

    validate_scalar_text(text)
    return _paragraph_base_level(text, fallback)


def resolve_strong_levels(
    text: str, paragraph_direction: str | None = None
) -> tuple[int, tuple[int, ...]]:
    """Resolve I1/I2 levels for text containing only strong characters.

    This is a deliberately small resolver for callers that need deterministic
    levels without a shaping engine. Full weak/neutral/bracket resolution is a
    shaping responsibility; ``BidiLine`` starts from resolved runs.
    """

    validate_scalar_text(text)
    fallback = paragraph_direction or "ltr"
    base = (
        resolve_paragraph_level(text, fallback)
        if paragraph_direction is None
        else _paragraph_base_level("", fallback)
    )
    levels = []
    for grapheme in split_graphemes(text):
        value = bidi_class(ord(grapheme[0]))
        if value == "L":
            levels.append(base if base % 2 == 0 else base + 1)
        elif value in {"R", "AL"}:
            levels.append(base if base % 2 == 1 else base + 1)
        else:
            raise EditingModelError(
                "resolve_strong_levels accepts only L, R and AL characters"
            )
    return base, tuple(levels)


def _cluster_bidi_class(cluster: str) -> str:
    return bidi_class(ord(cluster[0]))


def _reset_l1_levels(
    levels: tuple[int, ...],
    paragraph_level: int,
    classes: Sequence[str],
    *,
    line_end: bool,
) -> tuple[int, ...]:
    result = list(levels)
    for index, value in enumerate(classes):
        if value not in {"S", "B"}:
            continue
        result[index] = paragraph_level
        cursor = index - 1
        while cursor >= 0 and classes[cursor] in _L1_RESETTABLE_CLASSES:
            result[cursor] = paragraph_level
            cursor -= 1
    if line_end:
        cursor = len(result) - 1
        while cursor >= 0 and classes[cursor] in _L1_RESETTABLE_CLASSES:
            result[cursor] = paragraph_level
            cursor -= 1
    return tuple(result)


def apply_l1_levels(
    graphemes: Sequence[str],
    levels: Sequence[int],
    paragraph_level: int,
    *,
    line_end: bool = True,
    classes: Sequence[str] | None = None,
) -> tuple[int, ...]:
    """Apply UAX #9 L1 to grapheme-aligned resolved levels."""

    if len(graphemes) != len(levels):
        raise EditingModelError("graphemes and levels must have the same length")
    levels = _validated_levels(levels)
    if (
        isinstance(paragraph_level, bool)
        or not isinstance(paragraph_level, int)
        or not 0 <= paragraph_level <= 125
    ):
        raise EditingModelError("paragraph level must be an integer in 0..125")
    if classes is None:
        classes = [_cluster_bidi_class(cluster) for cluster in graphemes]
    if len(classes) != len(levels):
        raise EditingModelError("classes and levels must have the same length")
    return _reset_l1_levels(
        levels,
        paragraph_level,
        classes,
        line_end=line_end,
    )


class BidiLine:
    """A shaped line with resolved runs, caret stops and visual geometry.

    Levels are the resolved embedding levels (UAX #9 through I2). By default
    those levels are already L1-reset. Passing ``bidi_classes`` (or its
    ``classes`` alias) applies L1 to the supplied levels before L2 reordering.
    This class owns L1/L2 reordering and the projection from logical selections
    to visual geometry. A shaping host supplies the resolved runs and caret x
    positions.
    """

    def __init__(
        self,
        grapheme_count: int,
        runs: Iterable[BidiRun | dict],
        paragraph_level: int,
        caret_stops: Iterable[CaretStop | dict],
        *,
        visual_x: Sequence[int] | None = None,
        line: int = 0,
        bidi_classes: Sequence[str] | None = None,
        classes: Sequence[str] | None = None,
    ):
        if grapheme_count < 0:
            raise EditingModelError("grapheme count must be non-negative")
        if not 0 <= paragraph_level <= 125:
            raise EditingModelError("paragraph level must be in 0..125")
        self.grapheme_count = grapheme_count
        self.paragraph_level = paragraph_level
        self.line = line
        self.runs = tuple(
            run if isinstance(run, BidiRun) else BidiRun.from_json(run)
            for run in runs
        )
        self.resolved_levels = levels_from_runs(grapheme_count, self.runs)
        if bidi_classes is not None and classes is not None:
            raise EditingModelError(
                "provide either bidi_classes or classes, not both"
            )
        if bidi_classes is None:
            bidi_classes = classes
        self.bidi_classes = (
            tuple(bidi_classes) if bidi_classes is not None else None
        )
        if self.bidi_classes is None:
            self.levels = self.resolved_levels
        else:
            if len(self.bidi_classes) != grapheme_count:
                raise EditingModelError(
                    "classes and levels must have the same length"
                )
            self.levels = _reset_l1_levels(
                self.resolved_levels,
                paragraph_level,
                self.bidi_classes,
                line_end=True,
            )
        self.visual_order = reorder_levels(self.levels)
        self.logical_to_visual = {
            logical: visual for visual, logical in enumerate(self.visual_order)
        }
        self.caret_stops = tuple(
            stop if isinstance(stop, CaretStop) else CaretStop.from_json(stop)
            for stop in caret_stops
        )
        self._validate_stops()
        self._stops_by_key = {}
        for stop in self.caret_stops:
            key = (stop.logical_offset, stop.affinity)
            if key in self._stops_by_key:
                raise EditingModelError(
                    "caret stops must be unique by logical offset and affinity"
                )
            self._stops_by_key[key] = stop
        self._edge_x = self._resolve_visual_x(visual_x)

    def _validate_stops(self):
        indices = [stop.visual_index for stop in self.caret_stops]
        if indices != list(range(len(indices))):
            raise EditingModelError("caret visual indices must be contiguous from zero")
        x_values = [stop.x for stop in self.caret_stops]
        if x_values != sorted(x_values):
            raise EditingModelError("caret stops must be ordered by x")
        logical_offsets = set()
        for stop in self.caret_stops:
            if stop.logical_offset > self.grapheme_count:
                raise EditingModelError("caret offset is outside the line")
            logical_offsets.add(stop.logical_offset)
        if logical_offsets != set(range(self.grapheme_count + 1)):
            raise EditingModelError("every logical boundary must have a caret stop")

    def _resolve_visual_x(self, visual_x: Sequence[int] | None) -> tuple[int, ...]:
        if visual_x is None:
            coordinates = tuple(sorted({stop.x for stop in self.caret_stops}))
            if len(coordinates) == self.grapheme_count + 1:
                visual_x = coordinates
            else:
                visual_x = self._infer_coincident_edges()
        result = tuple(visual_x)
        if len(result) != self.grapheme_count + 1:
            raise EditingModelError(
                "visual_x must contain one edge for every grapheme boundary"
            )
        if any(value < 0 for value in result):
            raise EditingModelError("visual x coordinates must be non-negative")
        if any(left > right for left, right in zip(result, result[1:])):
            raise EditingModelError("visual x coordinates must be non-decreasing")
        return result

    def _infer_coincident_edges(self) -> list[int]:
        # Downstream is the logical start of a cluster and upstream is its end.
        boundaries = [[] for _ in range(self.grapheme_count + 1)]
        for visual, logical in enumerate(self.visual_order):
            start, end = visual, visual + 1
            if self.levels[logical] % 2:
                start, end = end, start
            boundaries[start].append((logical, Affinity.DOWNSTREAM))
            boundaries[end].append((logical + 1, Affinity.UPSTREAM))

        edges = []
        for keys in boundaries:
            positions = {
                self._stops_by_key[key].x for key in keys if key in self._stops_by_key
            }
            if not positions:
                # A terminal offset has one adjacent cluster, so its other
                # affinity can still identify this edge at a direction change.
                terminal_keys = [
                    key for key in keys if key[0] in (0, self.grapheme_count)
                ]
                positions = {
                    self._stops_by_key[offset, affinity].x
                    for offset, _ in terminal_keys or keys
                    for affinity in Affinity
                    if (offset, affinity) in self._stops_by_key
                }
            if len(positions) != 1:
                raise EditingModelError("cannot infer visual_x from caret stops")
            edges.append(positions.pop())
        return edges

    @property
    def logical_to_visual_non_monotonic(self) -> bool:
        offsets = [stop.logical_offset for stop in self.caret_stops]
        return any(left > right for left, right in zip(offsets, offsets[1:]))

    def caret_stop(
        self, logical_offset: int, affinity: Affinity | str
    ) -> CaretStop:
        if not 0 <= logical_offset <= self.grapheme_count:
            raise SelectionError("caret logical offset is outside the line")
        try:
            affinity = Affinity(affinity)
        except ValueError as error:
            raise EditingModelError(f"unknown caret affinity {affinity!r}") from error
        try:
            return self._stops_by_key[(logical_offset, affinity)]
        except KeyError as error:
            raise EditingModelError(
                f"no {affinity.value} caret stop at logical offset {logical_offset}"
            ) from error

    def stops_for(self, logical_offset: int) -> tuple[CaretStop, ...]:
        return tuple(
            stop
            for stop in self.caret_stops
            if stop.logical_offset == logical_offset
        )

    def move_visual(
        self, stop: CaretStop, delta: int
    ) -> CaretStop | None:
        """Move to the next distinct visual position.

        Multiple logical stops can share one x coordinate at a directional
        boundary. Arrow movement treats those as one visual position and lands
        on the downstream stop when moving right and the upstream stop when
        moving left.
        """

        if delta not in {-1, 1}:
            raise EditingModelError("visual caret movement accepts -1 or +1")
        try:
            self.caret_stops.index(stop)
        except ValueError as error:
            raise EditingModelError("caret stop does not belong to this line") from error
        if delta > 0:
            coordinate = min(
                (item.x for item in self.caret_stops if item.x > stop.x),
                default=None,
            )
            preference = Affinity.DOWNSTREAM
        else:
            coordinate = max(
                (item.x for item in self.caret_stops if item.x < stop.x),
                default=None,
            )
            preference = Affinity.UPSTREAM
        if coordinate is None:
            return None
        candidates = [
            item for item in self.caret_stops if item.x == coordinate
        ]
        for candidate in candidates:
            if candidate.affinity is preference:
                return candidate
        return candidates[0] if delta > 0 else candidates[-1]

    def move_right(self, stop: CaretStop) -> CaretStop | None:
        return self.move_visual(stop, 1)

    def move_left(self, stop: CaretStop) -> CaretStop | None:
        return self.move_visual(stop, -1)

    def _selected_visual_groups(self, start: int, end: int) -> list[tuple[int, int]]:
        selected = set(range(start, end))
        positions = [
            visual
            for visual, logical in enumerate(self.visual_order)
            if logical in selected
        ]
        groups = []
        for position in positions:
            if groups and position == groups[-1][1] + 1:
                groups[-1] = (groups[-1][0], position)
            else:
                groups.append((position, position))
        return groups

    def selection_rectangles(
        self, selection: Selection | tuple[int, int]
    ) -> tuple[Rect, ...]:
        """Project a logical selection to contiguous visual rectangles."""

        if isinstance(selection, Selection):
            selection.validate(self.grapheme_count)
            start, end = selection.start, selection.end
        else:
            start, end = selection
            if not 0 <= start <= end <= self.grapheme_count:
                raise SelectionError(f"invalid logical range {start}:{end}")
        if start == end:
            return ()
        rectangles = []
        for first, last in self._selected_visual_groups(start, end):
            left = self._edge_x[first]
            right = self._edge_x[last + 1]
            rectangles.append(
                Rect(line=self.line, x=min(left, right), width=abs(right - left))
            )
        return tuple(rectangles)

    def selection_json(
        self, selection: Selection | tuple[int, int]
    ) -> list[dict[str, int]]:
        return [rect.to_json() for rect in self.selection_rectangles(selection)]


__all__ = [
    "Affinity",
    "BidiLine",
    "BidiRun",
    "CaretStop",
    "Rect",
    "apply_l1_levels",
    "levels_from_runs",
    "reorder_levels",
    "resolve_paragraph_level",
    "resolve_strong_levels",
    "runs_from_levels",
]
