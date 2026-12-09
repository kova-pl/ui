"""Editable text fields, IME lifecycle and undo/redo transactions."""

from __future__ import annotations

from bisect import bisect_left, bisect_right
from dataclasses import dataclass

from .errors import CompositionError, EditingModelError, SelectionError
from .graphemes import split_graphemes
from .offsets import TextMetrics
from .selection import Selection
from .unicode_properties import validate_scalar_text


@dataclass(frozen=True)
class Composition:
    preedit: str
    selection: Selection

    def to_json(self) -> dict[str, object]:
        return {
            "preedit": self.preedit,
            "selection": self.selection.to_json(),
        }


@dataclass(frozen=True)
class TextChange:
    kind: str
    before_text: str
    after_text: str
    selection: Selection
    revision: int

    def to_json(self) -> dict[str, object]:
        return {
            "kind": self.kind,
            "before_text": self.before_text,
            "after_text": self.after_text,
            "selection": self.selection.to_json(),
            "revision": self.revision,
        }


@dataclass(frozen=True)
class _Snapshot:
    text: str
    selection: Selection


def _caret_after_insertion(
    scalar_boundaries: tuple[int, ...],
    raw_scalar_end: int,
    *,
    to_cluster_end: bool,
) -> int:
    """Map an insertion endpoint to the requested cluster boundary."""

    if to_cluster_end:
        return bisect_left(scalar_boundaries, raw_scalar_end)
    return bisect_right(scalar_boundaries, raw_scalar_end) - 1


class TextField:
    """One editable control with grapheme-native selection and IME state."""

    def __init__(
        self,
        name: str,
        text: str = "",
        selection: Selection | None = None,
    ):
        validate_scalar_text(text)
        self.name = name
        self._text = text
        self._metrics = TextMetrics.from_text(text)
        if selection is None:
            selection = Selection(self._metrics.grapheme_count, self._metrics.grapheme_count)
        self._selection = selection.validate(self._metrics.grapheme_count)
        self._composition: Composition | None = None
        self._composition_captured: Selection | None = None
        self._composition_text = text
        self._undo: list[_Snapshot] = []
        self._redo: list[_Snapshot] = []
        self._changes: list[TextChange] = []
        self._revision = 0

    @property
    def text(self) -> str:
        return self._text

    @property
    def selection(self) -> Selection:
        return self._selection

    @property
    def composition(self) -> Composition | None:
        return self._composition

    @property
    def graphemes(self) -> tuple[str, ...]:
        return self._metrics.graphemes

    @property
    def grapheme_count(self) -> int:
        return self._metrics.grapheme_count

    @property
    def metrics(self) -> TextMetrics:
        return self._metrics

    @property
    def changes(self) -> tuple[TextChange, ...]:
        return tuple(self._changes)

    @property
    def revision(self) -> int:
        return self._revision

    @property
    def can_undo(self) -> bool:
        return bool(self._undo)

    @property
    def can_redo(self) -> bool:
        return bool(self._redo)

    def state_json(self) -> dict[str, object]:
        return {
            "text": self._text,
            "selection": self._selection.to_json(),
            "composition": self._composition.to_json() if self._composition else None,
        }

    def _snapshot(self) -> _Snapshot:
        return _Snapshot(self._text, self._selection)

    def _emit(
        self,
        kind: str,
        before: _Snapshot,
        *,
        always_emit: bool = False,
    ) -> TextChange:
        changed = (
            before.text != self._text or before.selection != self._selection
        )
        if not changed and not always_emit:
            raise EditingModelError("edit did not change text or selection")
        self._revision += 1
        change = TextChange(
            kind=kind,
            before_text=before.text,
            after_text=self._text,
            selection=self._selection,
            revision=self._revision,
        )
        self._changes.append(change)
        return change

    def _record(
        self,
        kind: str,
        before: _Snapshot,
        *,
        always_emit: bool = False,
    ) -> TextChange:
        changed = (
            before.text != self._text or before.selection != self._selection
        )
        if changed:
            self._undo.append(before)
            self._redo.clear()
        return self._emit(kind, before, always_emit=always_emit)

    def _require_no_composition(self, operation: str):
        if self._composition is not None:
            raise CompositionError(
                f"cannot {operation} while an IME composition is active"
            )

    def _validate_preedit(
        self, preedit: str, selection: Selection
    ) -> tuple[str, tuple[str, ...]]:
        validate_scalar_text(preedit)
        graphemes = split_graphemes(preedit)
        selection.validate(len(graphemes))
        return preedit, graphemes

    def _replace_range(
        self,
        start: int,
        end: int,
        text: str,
        *,
        caret_to_cluster_end: bool = False,
    ) -> int:
        start_scalar = self._metrics.scalar_boundaries[start]
        end_scalar = self._metrics.scalar_boundaries[end]
        new_text = self._text[:start_scalar] + text + self._text[end_scalar:]
        raw_caret = start_scalar + len(text)
        metrics = TextMetrics.from_text(new_text)
        caret = _caret_after_insertion(
            metrics.scalar_boundaries,
            raw_caret,
            to_cluster_end=bool(text) or caret_to_cluster_end,
        )
        self._text = new_text
        self._metrics = metrics
        self._selection = Selection(caret, caret)
        return caret

    def replace_selection(self, text: str, *, kind: str = "replace") -> TextChange:
        """Replace the current selection as one undoable transaction."""

        self._require_no_composition("replace text")
        validate_scalar_text(text)
        before = self._snapshot()
        self._replace_range(self._selection.start, self._selection.end, text)
        if before.text == self._text and before.selection == self._selection:
            raise EditingModelError("edit did not change text or selection")
        return self._record(kind, before)

    def insert(self, text: str) -> TextChange:
        return self.replace_selection(text, kind="insert")

    def insert_newline(self) -> TextChange:
        return self.replace_selection("\n", kind="insert")

    def set_value(
        self,
        value: str,
        selection: Selection | None = None,
        *,
        kind: str = "set_value",
    ) -> TextChange:
        """Replace the whole field, preserving an optional local selection."""

        self._require_no_composition("set the field value")
        validate_scalar_text(value)
        metrics = TextMetrics.from_text(value)
        if selection is None:
            selection = Selection(metrics.grapheme_count, metrics.grapheme_count)
        selection.validate(metrics.grapheme_count)
        before = self._snapshot()
        self._text = value
        self._metrics = metrics
        self._selection = selection
        return self._record(kind, before, always_emit=True)

    def delete_backward(self) -> TextChange | None:
        self._require_no_composition("delete text")
        if not self._selection.collapsed:
            return self.replace_selection("", kind="delete")
        if self._selection.focus == 0:
            return None
        start = self._selection.focus - 1
        before = self._snapshot()
        self._replace_range(start, self._selection.focus, "")
        return self._record("delete", before)

    def delete_forward(self) -> TextChange | None:
        self._require_no_composition("delete text")
        if not self._selection.collapsed:
            return self.replace_selection("", kind="delete")
        if self._selection.focus >= self.grapheme_count:
            return None
        before = self._snapshot()
        self._replace_range(self._selection.focus, self._selection.focus + 1, "")
        return self._record("delete", before)

    def set_selection(self, selection: Selection) -> Selection:
        self._selection = selection.validate(self.grapheme_count)
        return self._selection

    def move_to(self, grapheme_offset: int, *, extend: bool = False) -> Selection:
        if (
            isinstance(grapheme_offset, bool)
            or not isinstance(grapheme_offset, int)
            or grapheme_offset < 0
            or grapheme_offset > self.grapheme_count
        ):
            raise SelectionError(
                f"caret offset {grapheme_offset!r} is outside 0..{self.grapheme_count}"
            )
        if extend:
            self._selection = Selection(self._selection.anchor, grapheme_offset)
        else:
            self._selection = Selection(grapheme_offset, grapheme_offset)
        return self._selection

    def move_graphemes(self, delta: int, *, extend: bool = False) -> Selection:
        if delta == 0:
            return self._selection
        if not extend and not self._selection.collapsed:
            target = self._selection.start if delta < 0 else self._selection.end
            return self.move_to(target)
        if delta < 0:
            target = max(0, self._selection.focus + delta)
        else:
            target = min(self.grapheme_count, self._selection.focus + delta)
        return self.move_to(target, extend=extend)

    def move_left(self, *, extend: bool = False) -> Selection:
        return self.move_graphemes(-1, extend=extend)

    def move_right(self, *, extend: bool = False) -> Selection:
        return self.move_graphemes(1, extend=extend)

    def move_to_start(self, *, extend: bool = False) -> Selection:
        return self.move_to(0, extend=extend)

    def move_to_end(self, *, extend: bool = False) -> Selection:
        return self.move_to(self.grapheme_count, extend=extend)

    def select_all(self) -> Selection:
        self._selection = Selection(0, self.grapheme_count)
        return self._selection

    def ime_start(
        self,
        *,
        selection: Selection | None = None,
        preedit: str = "",
        composition_selection: Selection | None = None,
    ) -> Composition:
        if self._composition is not None:
            raise CompositionError("IME composition is already active")
        if selection is not None:
            selection.validate(self.grapheme_count)
            if selection != self._selection:
                raise CompositionError(
                    "IME start must capture the current selection"
                )
        if composition_selection is None:
            composition_selection = Selection(0, 0)
        preedit, _ = self._validate_preedit(preedit, composition_selection)
        self._composition_captured = self._selection
        self._composition_text = self._text
        self._composition = Composition(preedit, composition_selection)
        return self._composition

    def ime_update(
        self, preedit: str, composition_selection: Selection
    ) -> Composition:
        if self._composition is None:
            raise CompositionError("IME composition is not active")
        preedit, _ = self._validate_preedit(preedit, composition_selection)
        self._composition = Composition(preedit, composition_selection)
        return self._composition

    def ime_commit(self, text: str) -> TextChange:
        if self._composition is None:
            raise CompositionError("IME composition is not active")
        validate_scalar_text(text)
        if self._text != self._composition_text:
            raise CompositionError("composed field changed before commit")
        captured = self._composition_captured
        if captured is None:
            raise CompositionError("IME composition has no captured selection")
        before = self._snapshot()
        self._replace_range(
            captured.start,
            captured.end,
            text,
            caret_to_cluster_end=True,
        )
        self._composition = None
        self._composition_captured = None
        return self._record("ime_commit", before, always_emit=True)

    def ime_cancel(self) -> Composition:
        if self._composition is None:
            raise CompositionError("IME composition is not active")
        if self._text != self._composition_text or self._composition_captured is None:
            raise CompositionError("composed field changed before cancellation")
        cancelled = self._composition
        self._selection = self._composition_captured
        self._composition = None
        self._composition_captured = None
        return cancelled

    def undo(self) -> bool:
        self._require_no_composition("undo")
        if not self._undo:
            return False
        current = self._snapshot()
        target = self._undo.pop()
        self._redo.append(current)
        self._text = target.text
        self._selection = target.selection
        self._metrics = TextMetrics.from_text(target.text)
        self._emit("undo", current, always_emit=True)
        return True

    def redo(self) -> bool:
        self._require_no_composition("redo")
        if not self._redo:
            return False
        current = self._snapshot()
        target = self._redo.pop()
        self._undo.append(current)
        self._text = target.text
        self._selection = target.selection
        self._metrics = TextMetrics.from_text(target.text)
        self._emit("redo", current, always_emit=True)
        return True


class EditingModel:
    """A collection of fields with isolated IME and editing histories."""

    def __init__(self, fields: dict[str, TextField] | None = None):
        self.fields: dict[str, TextField] = {}
        self.focused: str | None = None
        for name, field in (fields or {}).items():
            if name != field.name:
                raise EditingModelError(
                    f"field key {name!r} does not match field name {field.name!r}"
                )
            self.add_field(field)

    def add_field(self, field: TextField) -> None:
        if field.name in self.fields:
            raise EditingModelError(f"duplicate field {field.name!r}")
        self.fields[field.name] = field

    def field(self, name: str) -> TextField:
        try:
            return self.fields[name]
        except KeyError as error:
            raise EditingModelError(f"unknown field {name!r}") from error

    def agent_set_value(self, name: str, value: str) -> TextChange:
        target = self.field(name)
        selection = target.selection if self.focused == name else None
        return target.set_value(value, selection=selection, kind="agent_set_value")

    def focus(self, name: str | None) -> Composition | None:
        """Move focus without cancelling an IME composition.

        The contract requires focus changes to be independent from composition
        termination. This method deliberately returns the target's composition
        rather than mutating it.
        """

        if name is None:
            self.focused = None
            return None
        target = self.field(name)
        self.focused = name
        return target.composition


__all__ = [
    "Composition",
    "EditingModel",
    "TextChange",
    "TextField",
]
