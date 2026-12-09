## APPLIES_WHEN

R1 or xhigh review of host threading, agent dispatch, render lifetimes, hot reload or FFI.

## INVARIANTS & FORBIDDEN_ANTIPATTERNS

- Map lock order across approval, dispatch and teardown in `src/ui/agent_bridge.cpp`. Preserve release of the turn lock before synchronous UI dispatch and the deferred commit wait. Recheck handle liveness, approval and cancellation across boundaries that allow reentry.
- In `include/kova/ui_host/gpui_embed.hpp`, host calls are UI-thread bound with an exception for agent tools with thread-safe controllers. Check paired texture retain/release callbacks and keep imported resources alive through GPU completion. GPUI callback arguments are borrowed for the call.
- In `include/kova/ui/mount_batch.hpp`, use `OwnedMountBatch` to transfer a sealed frame across threads. Check borrowed batch, text and KView arena slices for invalidation. The caller owns the KView arena and the next use invalidates the exported frame.
- In `src/dev/fast_refresh.cpp`, verify frame quiescence for publication and the lifetime of the active and rollback generations. Review C linkage, field widths, offsets, error returns and exception containment at each changed FFI boundary.

## CANONICAL_COMMANDS

From the repo root, set `base` to the review base and `b` to a configured single-config build with testing enabled.

```sh
git diff "$base" HEAD -- include/kova src/ui src/ui_host src/dev src/runtime
cmake --build "$b" --target kova_ui_agent_bridge_tests kova_ui_host_gpui_tests \
  kova_dev_fast_refresh_tests kova_rt_kview_vm_tests
ctest --test-dir "$b" --output-on-failure --no-tests=error \
  -R '^(kova_ui_(agent_bridge|host_gpui)_tests|kova_(dev_fast_refresh|rt_kview_vm)_tests)$'
```

## EXIT_CHECKLIST

- Report file and line with the failing interleaving, invalid lifetime, or ABI mismatch and the observable effect.
- Record tested hosts and remaining platform or sanitizer coverage gaps.
