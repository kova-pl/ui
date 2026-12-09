"""Pinned Unicode 16 property lookup helpers."""

from __future__ import annotations

from bisect import bisect_right
from functools import lru_cache

from .unicode16 import (
    BIDI_CLASS,
    EXTENDED_PICTOGRAPHIC,
    GRAPHEME_CLUSTER_BREAK,
    INDIC_CONJUNCT_BREAK,
    UNICODE_VERSION,
)


class _RangeTable:
    def __init__(self, name: str, mapping: dict[str, tuple[tuple[int, int], ...]]):
        ranges = []
        for value, spans in mapping.items():
            ranges.extend((start, end, value) for start, end in spans)
        ranges.sort()
        self.name = name
        self.starts = tuple(start for start, _, _ in ranges)
        self.ends = tuple(end for _, end, _ in ranges)
        self.values = tuple(value for _, _, value in ranges)

    def lookup(self, codepoint: int):
        index = bisect_right(self.starts, codepoint) - 1
        if index >= 0 and codepoint <= self.ends[index]:
            return self.values[index]
        return None


_GRAPHEME_TABLE = _RangeTable("Grapheme_Cluster_Break", GRAPHEME_CLUSTER_BREAK)
_INCB_TABLE = _RangeTable("Indic_Conjunct_Break", INDIC_CONJUNCT_BREAK)
_BIDI_TABLE = _RangeTable("Bidi_Class", BIDI_CLASS)
_EP_STARTS = tuple(start for start, _ in EXTENDED_PICTOGRAPHIC)
_EP_ENDS = tuple(end for _, end in EXTENDED_PICTOGRAPHIC)


@lru_cache(maxsize=4096)
def grapheme_cluster_break(codepoint: int) -> str:
    return _GRAPHEME_TABLE.lookup(codepoint) or "Other"


@lru_cache(maxsize=4096)
def indic_conjunct_break(codepoint: int) -> str:
    return _INCB_TABLE.lookup(codepoint) or "None"


@lru_cache(maxsize=4096)
def bidi_class(codepoint: int) -> str:
    return _BIDI_TABLE.lookup(codepoint) or "L"


@lru_cache(maxsize=4096)
def is_extended_pictographic(codepoint: int) -> bool:
    index = bisect_right(_EP_STARTS, codepoint) - 1
    return index >= 0 and codepoint <= _EP_ENDS[index]


def validate_scalar_text(text: str) -> str:
    if not isinstance(text, str):
        raise TypeError("text must be a string")
    try:
        text.encode("utf-8", "strict")
    except UnicodeEncodeError as error:
        raise ValueError("text contains an unpaired surrogate") from error
    return text


__all__ = [
    "UNICODE_VERSION",
    "bidi_class",
    "grapheme_cluster_break",
    "indic_conjunct_break",
    "is_extended_pictographic",
    "validate_scalar_text",
]
