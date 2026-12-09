"""Grapheme-cluster selections."""

from __future__ import annotations

from dataclasses import dataclass

from .errors import SelectionError


@dataclass(frozen=True)
class Selection:
    """A selection whose endpoints are grapheme-cluster offsets."""

    anchor: int
    focus: int

    def __post_init__(self):
        if isinstance(self.anchor, bool) or not isinstance(self.anchor, int):
            raise SelectionError("selection anchor must be an integer")
        if isinstance(self.focus, bool) or not isinstance(self.focus, int):
            raise SelectionError("selection focus must be an integer")
        if self.anchor < 0 or self.focus < 0:
            raise SelectionError("selection offsets must be non-negative")

    @property
    def start(self) -> int:
        return min(self.anchor, self.focus)

    @property
    def end(self) -> int:
        return max(self.anchor, self.focus)

    @property
    def collapsed(self) -> bool:
        return self.anchor == self.focus

    def validate(self, grapheme_count: int) -> Selection:
        if self.anchor > grapheme_count or self.focus > grapheme_count:
            raise SelectionError(
                f"selection {self.anchor}:{self.focus} is outside "
                f"{grapheme_count} grapheme clusters"
            )
        return self

    @classmethod
    def collapsed_at(cls, offset: int) -> Selection:
        return cls(offset, offset)

    def with_focus(self, focus: int) -> Selection:
        return Selection(self.anchor, focus)

    def to_json(self) -> dict[str, int]:
        return {"anchor": self.anchor, "focus": self.focus}

    @classmethod
    def from_json(cls, value: dict[str, int]) -> Selection:
        if set(value) != {"anchor", "focus"}:
            raise SelectionError("selection must contain only anchor and focus")
        return cls(anchor=value["anchor"], focus=value["focus"])
