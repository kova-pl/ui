# M11.6 UI state storage audit

Scope covers literal capacity-one constructors in `x/ui` on the experimental UI branch. It excludes dynamic capacities, aliases and empty vectors followed by a single push. A site count measures source expressions, not allocations at runtime.

| Pattern | da37158 | 0677217 | Interpretation |
|---|---:|---:|---|
| `Vec[…].with_capacity(1)` including BoundedVec | 12 | 2 | Both remaining sites return event lists from `flush_escape` and `flush`. These lists may be empty or grow as pending bytes are replayed. |
| `BoundedVec[…].new(1)` | 23 | 21 | Both removed slots carried decoder progress. The remaining sites require separate lifetime analysis. |

Reproduce either count at a chosen revision.

```sh
git grep -E 'Vec\[.*\]\.with_capacity\(1\)' 0677217 -- x/ui
git grep -E 'BoundedVec\[.*\]\.new\(1\)' 0677217 -- x/ui
```

## Ownership decisions

- Agent views now store the last slash command, diff mode and two constructors' cached heights as fields. A shared Markdown surface retains one selection. Each view caches its own height. The caller must keep the surface alive until borrowed views are destroyed.
- Surfaces now retain a scalar Fenwick total and a selection field. SumTree and Waveform dropped redundant liveness slots. The workspace embeds both tab groups and owns their arrays. Their active indices live beside each array.
- TableSelectionState now has value semantics. Bind it with `let mut` before calling `select` or `clear`. A copy is an independent snapshot. The original tree contains no other Kova call sites. External users that relied on sharing need a single mutable owner. This is a source and behavior change.
- The ANSI parser passes its event list by mutable borrow and returns progress as a Bool. It keeps partial input across calls without boolean output slots.
- Paragraph shaping consumes spans and boxes explicitly. A custom slow shaper and the column-width policy must finish synchronously because painting borrows block slices. The public painting entry declares IO. Buffer-only submission requires the corrected SDK effects.

This work leaves existing PoolMgr and Arena raw-pointer wrappers in place. A scalar stored in an inner record does not make the external handle safe after destruction.

## Remaining bounded storage

| Sites | Purpose | Migration constraint |
|---:|---|---|
| 8 | Combo box, focus, form, listbox, slider state | Preserve observer and callback identity across component copies. |
| 3 | Command palette and command registry | Preserve shared command registration and open state. |
| 5 | Canvas header, desktop queue, hybrid presenter, two Host ABI slots | Establish which address or handle is retained by each consumer before changing storage. |
| 5 | Incremental oracle, diagnostic counter, scroll domain, IME mapping, shaper counters | Separate traversal-local outputs from state observed through long-lived handles. |

## Native checks

On macOS arm64, run each file separately with the experimental 0.5.1 compiler that includes both the payload-projection and SDK-effect fixes.

```bash
set -e
ulimit -s 32768
for source in tests/pure_kova/test_{composer_submission,dock_tab_storage,markdown_storage,patch_card_storage,sum_tree_storage,table_selection_value,waveform_storage}.kova \
    tests/agent_views/test_agent_interactions.kova tests/issues/001_tui/input_test.kova tests/pure_kova/test_paragraph_shaper_and_rich_doc.kova
do
    "$KOVA_BIN" run --verify-llvm --sanitize=mem "$source"
done
```

All ten files above passed with LLVM verification and memory checking on the macOS arm64 Stage-1 compiler built from fbdfd8f86. The paragraph test transfers owned recording fields in the pattern and drops both tapes before the associated surfaces. SumTree, dock tabs and terminal input also ran at opt level 2 during migration.

The separate host-linked variable-list test now uses the current C ABI spelling. The full test passed checking and object generation. Its non-host assertions ran separately. The native scene library still failed to build, so the 120 host scroll rounds have no runtime result. No native host screenshot, cross-platform run or heap reduction measurement is implied.
