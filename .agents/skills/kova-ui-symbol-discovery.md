## APPLIES_WHEN

Adding a UI helper, resolving an undefined symbol, or bridging Kova code to a host.

## INVARIANTS & FORBIDDEN_ANTIPATTERNS

- Check `include/kova/ui/` for `kova::ui`, `include/kova/ui_host/` for `kova::ui_host`, and `include/kova/view_backend/` for `kova::view_backend`. The KView VM and GPUI embed entry points use C linkage.
- Trace a declaration to its definition, a caller or test, and its target in `CMakeLists.txt`. The Canvas C exports in `src/ui/canvas_ffi.cpp` are called from `x/ui/canvas.kova`. Find the existing declaration before adding a binding.
- Match units, lifetime and failure semantics before reusing a symbol. A forwarding wrapper needs a concrete conversion or ownership boundary. Keep the patch within the task's added and deleted LOC budget.

## CANONICAL_COMMANDS

From the repo root, set `b` to a configured single-config build directory.

```sh
rg -n '\b(kova_gpui_view_create|kova_pal_render_tape_replay_rgba|kova_kview_execute|LayoutPipeline)\b' include src std x tests
rg -n 'add_library\((kova_ui_host_gpui|kova_kview_rt|kova_ui) ' CMakeLists.txt
cmake --build "$b" --target kova_ui_host_gpui kova_kview_rt
nm -g "$b/libkova_ui_host_gpui.a" "$b/libkova_kview_rt.a" \
  | rg ' [TW] _?(kova_gpui_view_create|kova_kview_execute)$'
git diff --numstat HEAD
```

The archive query is for macOS/Linux. For Canvas, inspect the exports from the platform's `libkova_ui.a` static archive.

## EXIT_CHECKLIST

- Located the owning target, matched the declaration and verified the applicable symbol and caller.
- Reused the current contract or documented the boundary that needs a new API.
