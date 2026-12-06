## APPLIES_WHEN

Changing layout, rendering, host parity, or the Settings conformance pipeline.

## INVARIANTS & FORBIDDEN_ANTIPATTERNS

- Trace layout and mount output through `include/kova/ui/layout_pipeline.hpp` and `include/kova/ui/mount_batch.hpp`. Confirm the affected geometry, clipping or interaction in the relevant host. Use the virtual clock in `include/kova/ui/sim_window.hpp` for deterministic simulator timing.
- Keep the Settings view, agent sidecar, snapshot, trajectory and parity fixtures in `conformance/fixtures/` coherent. Establish the intended behavioral change before updating expectations.
- Use a separate build directory per worker. CTest writes simulator results and evidence under that build's `.kova-cache/`. Run the simulator, record step and verification together so the evidence matches the binary and fixture digests. Simulator results cover the sim host.

## CANONICAL_COMMANDS

From the repo root, set `b` to a worker-local build directory. The native build needs ICU, PangoCairo and libwebp.

```sh
cmake -S . -B "$b" -DBUILD_TESTING=ON -DKOVA_UI_KOVA_BIN=
cmake --build "$b" --target kova-ui kova_ui_conformance_tests \
  kova_ui_layout_parity_tests kova_ui_sim_pipeline_tests kova_view_ssr_html_tests
ctest --test-dir "$b" --output-on-failure --no-tests=error \
  -R '^kova_ui_(conformance_tests|layout_parity_tests|sim_pipeline_tests|record_sim_evidence|verify_settings)$'
```

For Web changes, select `^kova_(view_ssr_html_tests|wasm_ui_resume)$` in CTest when Node is available. Select `^kova_ui_layout_browser_parity$` for live parity when CMake finds Chromium-compatible Chrome and Python. For compiler-driven coverage, run `KOVA_BIN="$compiler" ./scripts/test.sh` with a compatible Stage-1 toolchain.

## EXIT_CHECKLIST

- Verified the affected rendering or interaction and the applicable fixture gate.
- Confirmed recording and verification succeeded for the exercised host. Record platform coverage gaps.
