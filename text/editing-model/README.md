# Standalone text editing model

This directory implements the `kova.ui.host-semantics.v1` text-position
model independently of the native host adapters. It is a dependency-free
Python 3.10+ package.

## Model

- `graphemes.py` implements UAX #29 extended grapheme clusters, pinned to
  Unicode 16.0.0. The checked-in property tables are generated from the UCD
  16.0.0 `GraphemeBreakProperty.txt`, `emoji-data.txt`,
  `DerivedCoreProperties.txt` and `DerivedBidiClass.txt` files.
- `offsets.py` converts exact cluster boundaries between UTF-8 bytes, UTF-16
  code units, Unicode scalar indices and grapheme indices. Native offsets that
  land inside a cluster, a surrogate pair or a multi-byte sequence are
  rejected rather than snapped.
- `bidi.py` applies UAX #9 L1 level resets and L2 visual reordering to resolved
  runs. It validates shaped caret stops, resolves both caret affinities, walks
  arrow-key movement by distinct visual positions, and projects logical
  selections to contiguous visual rectangles without splitting a cluster.
  `BidiLine` accepts original bidi classes through `bidi_classes` when the
  supplied runs still contain pre-L1 levels; already-reset levels can use the
  existing constructor path unchanged.
- `document.py` implements IME start/update/commit/cancel, composition-local
  selections, post-commit re-segmentation, exact one-step IME undo records and
  ordinary undo/redo transactions.
- `unicode16.py` is generated. To rebuild it, provide the four UCD files under
  a directory and run:

  ```sh
  python3 text/editing-model/tools/generate_unicode16_data.py \
    --ucd /path/to/ucd-16.0.0 \
    --output text/editing-model/editing_model/unicode16.py
  ```

The BiDi layer starts from resolved embedding runs, matching the contract's
shaped-line boundary. The host or shaper owns weak, neutral and bracket
resolution. This package owns L1/L2 reordering, visual selection projection and
caret affinity. A small `resolve_strong_levels` helper is included for
deterministic strong-only tests.

## Usage

```python
from editing_model import Selection, TextField, TextMetrics

field = TextField("project", "A👩🏽‍💻é", Selection(0, 0))
field.move_right()
assert field.selection == Selection(1, 1)

metrics = TextMetrics.from_text(field.text)
assert metrics.to_native(2, "utf16") == 8

field.move_to_end()
field.ime_start(preedit="に", composition_selection=Selection(1, 1))
field.ime_update("にほん", Selection(3, 3))
field.ime_commit("日本")
assert field.text == "A👩🏽‍💻é日本"
assert field.selection == Selection(5, 5)
assert field.undo()
```

Use a host unit from `HOST_OFFSET_UNITS` or `host_offset_unit(host)`:

| Hosts | Unit |
| --- | --- |
| macOS, Windows, iOS, Android | `utf16` |
| Linux | `unicode_scalar` |

## Verification

```sh
bash tests/v2/162/run_tests.sh
```

The gate loads the normative text-position fixture, checks every case and
selection, and adds adversarial coverage for surrogate pairs, mixed RTL/LTR
runs, shared visual caret positions, decomposed Hangul, regional indicators,
ZWJ emoji, Indic conjuncts, IME commit/cancel and undo/redo. It reports
skipped tests as a failure.
