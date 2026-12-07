# UI benchmarks

All workloads are deterministic and use public repository pipelines rather
than pre-recorded timings. Numeric budgets are reported, not silently tuned.

## B9: SSR and 50-package Fast Refresh

```sh
python3 benchmarks/bench_ui_b9.py --bin build/benchmarks/kova_ui_b9_bench \
  --iterations 301 --warmup 64 --refresh-iterations 21 --packages 50
```

The native harness renders a 1,000-row keyed dynamic SSR view per sample and
drives a 50-package `DevPatchEngine`. Fast Refresh samples include the watcher
scan, production ViewHIR lowering via `lower_analysis_json`, SSR/CSS/KView
cache updates, and atomic publication. The harness supplies a small analysis
fixture with the edited values, so the timing starts at the saved edit and
excludes compiler analysis. The Python
wrapper enforces the default 50 us SSR P95 and 10 ms refresh P95 budgets unless
`--no-check` is supplied.

## 10,000-node reactive and frame workloads

```sh
./build/benchmarks/kova_ui_runtime_bench \
  --samples 31 --warmup 4 --frames 121 --json
```

The simulator workload mounts 10,000 reactive text labels and forces both
text (diff + full layout) and background paint fan-out. The frame section
measures:

- a software 512x512 Canvas through `GpuViewHost`;
- static shader frame submission through `ShaderCompositor`;
- the `GpuViewHost` render-thread and mailbox path, including tick-to-frame
  latency.

Every frame result includes FPS, mean, P50, P95, and maximum frame
milliseconds.

## Selector propagation

```sh
"/path/to/kova" run benchmarks/bench_ui_reactive_10k.kova
```

This Kova harness binds 10,000 direct state subscribers and 10,000 selector
rows. It verifies 150,000 direct callback deliveries across 15 frames and two
writer deliveries per sparse selector switch, then prints nanoseconds per
frame/switch.

## CTest

```sh
ctest --test-dir build -R 'b9|runtime_bench|reactive_10k' --output-on-failure
```

## MyGo 1.0 head-to-head comparison (`kova_ui_mygo_bench`)

```sh
./build/benchmarks/kova_ui_mygo_bench --runs=6 --benchtime-ms=120
./build/benchmarks/kova_ui_mygo_bench --json
```

Reproduces 17 retained-UI and application-scene workloads modeled after
`egoist/mygo` (`ui/framecost_bench_test.go`, `ui/animated_bench_test.go`,
`ui/list_bench_test.go`, `ui/diffscene_bench_test.go`, `ui/stress_bench_test.go`,
and `benchmarks/mygo/main.go`), reporting median/P95 latency, process-wide heap
bytes and allocations per operation, emitted `MountBatch` ops, and relayout
node counts.
