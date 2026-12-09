"""Exact host/native offset conversions for grapheme-aligned text."""

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum

from .errors import ClusterBoundaryError, SelectionError
from .graphemes import split_graphemes
from .selection import Selection
from .unicode_properties import validate_scalar_text


class OffsetUnit(str, Enum):
    UTF8 = "utf8"
    UTF16 = "utf16"
    UNICODE_SCALAR = "unicode_scalar"
    GRAPHEME = "grapheme"


HOST_OFFSET_UNITS = {
    "macos": OffsetUnit.UTF16,
    "windows": OffsetUnit.UTF16,
    "linux": OffsetUnit.UNICODE_SCALAR,
    "ios": OffsetUnit.UTF16,
    "android": OffsetUnit.UTF16,
}


def host_offset_unit(host: str) -> OffsetUnit:
    try:
        return HOST_OFFSET_UNITS[host]
    except KeyError as error:
        raise KeyError(f"unknown host {host!r}") from error


@dataclass(frozen=True)
class _BoundaryMap:
    name: str
    values: tuple[int, ...]
    reverse: dict[int, int]

    @classmethod
    def build(cls, name: str, values: list[int]) -> _BoundaryMap:
        reverse = {}
        for index, value in enumerate(values):
            previous = reverse.get(value)
            if previous is not None and previous != index:
                raise ValueError(f"{name} boundary values are not monotonic")
            reverse[value] = index
        return cls(name=name, values=tuple(values), reverse=reverse)

    @property
    def length(self) -> int:
        return self.values[-1]

    def to_native(self, grapheme_index: int, grapheme_count: int) -> int:
        if (
            isinstance(grapheme_index, bool)
            or not isinstance(grapheme_index, int)
            or grapheme_index < 0
            or grapheme_index > grapheme_count
        ):
            raise ClusterBoundaryError(
                f"grapheme index {grapheme_index!r} is outside 0..{grapheme_count}"
            )
        return self.values[grapheme_index]

    def to_grapheme(self, native_offset: int, grapheme_count: int) -> int:
        if isinstance(native_offset, bool) or not isinstance(native_offset, int):
            raise ClusterBoundaryError("native offset must be an integer")
        index = self.reverse.get(native_offset)
        if index is None:
            raise ClusterBoundaryError(
                f"{self.name} offset {native_offset} is inside a grapheme cluster"
            )
        if index > grapheme_count:
            raise ClusterBoundaryError(
                f"{self.name} offset {native_offset} is outside the text"
            )
        return index


@dataclass(frozen=True)
class TextMetrics:
    """The canonical native boundary table for a piece of text."""

    text: str
    graphemes: tuple[str, ...]
    scalar_boundaries: tuple[int, ...]
    utf8: tuple[int, ...]
    utf16: tuple[int, ...]
    _scalar_map: _BoundaryMap
    _utf8_map: _BoundaryMap
    _utf16_map: _BoundaryMap

    @classmethod
    def from_text(cls, text: str) -> TextMetrics:
        validate_scalar_text(text)
        graphemes = split_graphemes(text)
        scalar = [0]
        utf8 = [0]
        utf16 = [0]
        for grapheme in graphemes:
            scalar.append(scalar[-1] + len(grapheme))
            utf8.append(utf8[-1] + len(grapheme.encode("utf-8")))
            utf16.append(
                utf16[-1]
                + sum(2 if ord(character) > 0xFFFF else 1 for character in grapheme)
            )
        return cls(
            text=text,
            graphemes=graphemes,
            scalar_boundaries=tuple(scalar),
            utf8=tuple(utf8),
            utf16=tuple(utf16),
            _scalar_map=_BoundaryMap.build("unicode_scalar", scalar),
            _utf8_map=_BoundaryMap.build("utf8", utf8),
            _utf16_map=_BoundaryMap.build("utf16", utf16),
        )

    @property
    def grapheme_count(self) -> int:
        return len(self.graphemes)

    @property
    def utf8_length(self) -> int:
        return self.utf8[-1]

    @property
    def utf16_length(self) -> int:
        return self.utf16[-1]

    @property
    def scalar_count(self) -> int:
        return self.scalar_boundaries[-1]

    def _map(self, unit: OffsetUnit | str) -> _BoundaryMap:
        try:
            unit = OffsetUnit(unit)
        except ValueError as error:
            raise KeyError(f"unknown offset unit {unit!r}") from error
        if unit is OffsetUnit.GRAPHEME:
            values = list(range(self.grapheme_count + 1))
            return _BoundaryMap.build("grapheme", values)
        if unit is OffsetUnit.UTF8:
            return self._utf8_map
        if unit is OffsetUnit.UTF16:
            return self._utf16_map
        return self._scalar_map

    def boundaries(self, unit: OffsetUnit | str) -> tuple[int, ...]:
        """Return every native boundary for one offset unit."""

        if OffsetUnit(unit) is OffsetUnit.GRAPHEME:
            return tuple(range(self.grapheme_count + 1))
        return self._map(unit).values

    def to_native(self, grapheme_index: int, unit: OffsetUnit | str) -> int:
        """Convert a grapheme boundary to a native host offset."""

        return self._map(unit).to_native(grapheme_index, self.grapheme_count)

    def from_native(self, native_offset: int, unit: OffsetUnit | str) -> int:
        """Convert a native host offset to a grapheme boundary.

        An offset that points into UTF-8 bytes or UTF-16 surrogate pairs is
        rejected. It is never silently snapped, so every conversion round-trips
        exactly.
        """

        return self._map(unit).to_grapheme(native_offset, self.grapheme_count)

    def selection_to_native(
        self, selection: Selection, unit: OffsetUnit | str
    ) -> dict[str, int]:
        selection.validate(self.grapheme_count)
        return {
            "anchor": self.to_native(selection.anchor, unit),
            "focus": self.to_native(selection.focus, unit),
        }

    def selection_from_native(
        self, selection: dict[str, int], unit: OffsetUnit | str
    ) -> Selection:
        if set(selection) != {"anchor", "focus"}:
            raise SelectionError("native selection must contain anchor and focus")
        return Selection(
            anchor=self.from_native(selection["anchor"], unit),
            focus=self.from_native(selection["focus"], unit),
        )

    def range_to_native(
        self, start: int, end: int, unit: OffsetUnit | str
    ) -> list[int]:
        """Convert a normalized grapheme range to one native pair."""

        if start < 0 or end < start or end > self.grapheme_count:
            raise ClusterBoundaryError(f"invalid grapheme range {start}:{end}")
        return [self.to_native(start, unit), self.to_native(end, unit)]


__all__ = [
    "HOST_OFFSET_UNITS",
    "OffsetUnit",
    "TextMetrics",
    "host_offset_unit",
]
