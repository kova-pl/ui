"""UAX #29 extended grapheme cluster segmentation pinned to Unicode 16.0.0."""

from __future__ import annotations

from bisect import bisect_left, bisect_right

from .errors import ClusterBoundaryError
from .unicode_properties import (
    UNICODE_VERSION,
    grapheme_cluster_break,
    indic_conjunct_break,
    is_extended_pictographic,
    validate_scalar_text,
)


_CONTROL_CLASSES = frozenset({"Control", "CR", "LF"})
_HANGUL_LV_V = frozenset({"L", "V", "LV", "LVT"})
_HANGUL_V_T = frozenset({"V", "T"})
_HANGUL_T = frozenset({"T"})


def _joins(
    text: str, index: int, *, regional_indicator_run: int
) -> bool:
    previous = text[index - 1]
    current = text[index]
    previous_value = grapheme_cluster_break(ord(previous))
    current_value = grapheme_cluster_break(ord(current))

    if previous_value == "CR" and current_value == "LF":
        return True
    if previous_value in _CONTROL_CLASSES or current_value in _CONTROL_CLASSES:
        return False
    if previous_value == "L" and current_value in _HANGUL_LV_V:
        return True
    if previous_value in {"LV", "V"} and current_value in _HANGUL_V_T:
        return True
    if previous_value in {"LVT", "T"} and current_value in _HANGUL_T:
        return True
    if current_value in {"Extend", "ZWJ"}:
        return True
    if current_value == "SpacingMark":
        return True
    if previous_value == "Prepend":
        return True
    if _indic_conjunct_join(text, index):
        return True
    if is_extended_pictographic(ord(current)) and previous == "\u200d":
        cursor = index - 2
        while cursor >= 0 and grapheme_cluster_break(ord(text[cursor])) == "Extend":
            cursor -= 1
        if cursor >= 0 and is_extended_pictographic(ord(text[cursor])):
            return True
    if previous_value == "Regional_Indicator" and current_value == "Regional_Indicator":
        return regional_indicator_run % 2 == 1
    return False


def _indic_conjunct_join(text: str, index: int) -> bool:
    if indic_conjunct_break(ord(text[index])) != "Consonant":
        return False
    cursor = index - 1
    has_linker = False
    while cursor >= 0:
        value = indic_conjunct_break(ord(text[cursor]))
        if value not in {"Extend", "Linker"}:
            break
        has_linker = has_linker or value == "Linker"
        cursor -= 1
    return (
        has_linker
        and cursor >= 0
        and indic_conjunct_break(ord(text[cursor])) == "Consonant"
    )


def grapheme_ranges(text: str) -> tuple[tuple[int, int], ...]:
    """Return half-open scalar ranges for each extended grapheme cluster."""

    validate_scalar_text(text)
    if not text:
        return ()
    ranges = []
    start = 0
    regional_indicator_run = (
        1
        if grapheme_cluster_break(ord(text[0])) == "Regional_Indicator"
        else 0
    )
    for index in range(1, len(text)):
        joins = _joins(
            text,
            index,
            regional_indicator_run=regional_indicator_run,
        )
        if grapheme_cluster_break(ord(text[index])) == "Regional_Indicator":
            regional_indicator_run += 1
        else:
            regional_indicator_run = 0
        if joins:
            continue
        ranges.append((start, index))
        start = index
    ranges.append((start, len(text)))
    return tuple(ranges)


def split_graphemes(text: str) -> tuple[str, ...]:
    """Split text into UAX #29 extended grapheme clusters."""

    return tuple(text[start:end] for start, end in grapheme_ranges(text))


def grapheme_boundaries(text: str) -> tuple[int, ...]:
    """Return every cluster boundary as a Unicode scalar offset."""

    ranges = grapheme_ranges(text)
    if not ranges:
        return (0,)
    return (0, *(end for _, end in ranges))


def is_grapheme_boundary(text: str, scalar_offset: int) -> bool:
    boundaries = grapheme_boundaries(text)
    index = bisect_left(boundaries, scalar_offset)
    return index < len(boundaries) and boundaries[index] == scalar_offset


def _cursor_boundary(text: str, scalar_offset: int, *, after: bool) -> int:
    if isinstance(scalar_offset, bool) or not isinstance(scalar_offset, int):
        raise TypeError("scalar offset must be an integer")
    boundaries = grapheme_boundaries(text)
    index = bisect_left(boundaries, scalar_offset)
    if index >= len(boundaries) or boundaries[index] != scalar_offset:
        raise ClusterBoundaryError(
            f"scalar offset {scalar_offset} is not a grapheme boundary"
        )
    if after:
        if index + 1 >= len(boundaries):
            return boundaries[-1]
        return boundaries[index + 1]
    if index == 0:
        return boundaries[0]
    return boundaries[index - 1]


def next_grapheme_boundary(text: str, scalar_offset: int) -> int:
    """Return the scalar offset one grapheme to the right."""

    return _cursor_boundary(text, scalar_offset, after=True)


def previous_grapheme_boundary(text: str, scalar_offset: int) -> int:
    """Return the scalar offset one grapheme to the left."""

    return _cursor_boundary(text, scalar_offset, after=False)


def grapheme_index_at(text: str, scalar_offset: int) -> int:
    """Convert an exact scalar boundary to a grapheme-cluster index."""

    boundaries = grapheme_boundaries(text)
    index = bisect_right(boundaries, scalar_offset) - 1
    if index < 0 or boundaries[index] != scalar_offset:
        raise ClusterBoundaryError(
            f"scalar offset {scalar_offset} is not a grapheme boundary"
        )
    return index


__all__ = [
    "UNICODE_VERSION",
    "grapheme_boundaries",
    "grapheme_index_at",
    "grapheme_ranges",
    "is_grapheme_boundary",
    "next_grapheme_boundary",
    "previous_grapheme_boundary",
    "split_graphemes",
]
