"""Errors raised by the standalone text editing model."""


class EditingModelError(ValueError):
    """Base class for rejected text-model operations."""


class ClusterBoundaryError(EditingModelError):
    """A native offset or logical position is not on a grapheme boundary."""


class CompositionError(EditingModelError):
    """An IME lifecycle operation is invalid in the current state."""


class SelectionError(EditingModelError):
    """A selection is outside the text or otherwise malformed."""
