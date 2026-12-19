# UI benchmarks

All workloads are deterministic and use public repository pipelines rather
than pre-recorded timings. Numeric budgets are reported, not silently tuned.

## U1–U7 · Standalone suites / 独立基准

From the checkout root, use Python 3 and Kova 0.5.0. Set `KOVA_BIN` or pass
`--kova-bin` to override `kova` on PATH. The runner discovers present
`benchmarks/u[1-7]_*.kova` files. An explicitly requested missing suite fails.
在仓库根目录运行，无需第三方 Python 包。默认发现当前分支已有的套件，
也可用逗号指定子集。显式指定缺失套件会报错。

```sh
python3 benchmarks/run_ui_bench.py --scale smoke
python3 benchmarks/run_ui_bench.py --suites u5,u6,u7 --scale smoke --rounds 2 --out-md /tmp/ui-smoke.md
python3 benchmarks/run_ui_bench.py --scale default --out-json /tmp/ui.json --out-md /tmp/ui.md --benchstat-out /tmp/ui.txt
python3 benchmarks/run_ui_bench.py --suites u5,u6,u7 --sanitize-mem --scale smoke
```

| ID | Workload / 工作负载 | Measurement / 测量对象 |
|---|---|---|
| U1 | Reactive DAG / 响应式依赖图 | Signal propagation and resources / 信号传播与资源 |
| U2 | Layout / 布局 | Flex, grid and RTL layout / 弹性、网格与从右到左布局 |
| U3 | Scene frame pacing / 场景帧节奏 | Frame scratch and dirty updates / 帧临时内存与脏标记更新 |
| U4 | Kit data surfaces / 数据组件 | Grid windows and lazy trees / 表格视窗与懒加载树 |
| U5 | Code, diff and Markdown / 代码、差异与 Markdown | 5k / 100k code lines, 1k / 10k diff rows, 60 / 240 chunks |
| U6 | Desktop burst and decay / 桌面突发与回落 | 500 / 4000 steady frames, 20 / 120 heavy frames, then the same steady count per policy |
| U7 | Refresh and observation / 热刷新与观测 | 200 / 1000 slots, 2000 / 20000 frames per arm |

Counts above are smoke / default. Each release suite builds once, then runs in
fresh processes (one smoke round or three default rounds). Each emits one
`UI_BENCH_JSON` line. Checksums use unsigned 64-bit FNV-1a over workload
outputs. Preserve them as integers when reading JSON. Any change across
rounds fails the run. Timing and RSS vary.

表中规模按快速 / 完整排列。发布模式每套只编译一次，每轮启动独立进程。
快速模式默认一轮，完整模式默认三轮。校验值按无符号 64 位整数读取，
跨轮不一致立即失败。耗时与内存会波动。

### Interpreting results / 结果解读

- `total_ms` sums timed samples. Latency columns are nearest-rank percentiles
  in µs. `ops_per_sec` counts samples per timed second. Markdown shows
  round medians, the total time range and maximum RSS. JSON retains all
  rounds and median/min/max for common numeric fields. Each benchstat
  operation represents one round's timed work.
  总耗时为样本耗时之和，延迟单位为微秒，吞吐量按样本计。表格给出跨轮中位数、
  总耗时范围和峰值内存。JSON 保留逐轮指标，benchstat 每条记录对应一轮。
- **U5** times a 20-line viewport edit and draw, a 20-row side-by-side draw
  with pane extraction, or a growing Markdown preview parse. `lines_processed`
  sums code and diff rows. Surface construction is outside the timer.
  Kova 0.5.0 rejects named enum payloads in the AgentTimeline dependency
  chain (E0202), so the stream uses `parse_markdown_blocks`. Surface handle
  reuse crashed on this build. Fresh surfaces per page can push default RSS
  above 1 GiB.
  每个样本为 20 行视窗编辑绘制、20 行双栏差异绘制与文本提取，或追加一块后解析
  Markdown 全文。行数为代码与差异之和。受编译器限制，未测 AgentTimeline。
  每页新建画布，创建时间不计入样本，完整模式峰值内存可能超过 1 GiB。
- **U6** times individual frames across Adaptive, FirstChunkOnly and KeepAll.
  Retained values are bytes. Adaptive reports steady, burst peak before
  reset and final retention. `decay_ratio` is final / peak. Theme switches
  count one policy run. Sub-tick frame samples can read zero.
  三种策略逐帧计时。保留量按字节记录稳态、重置前突发峰值和回落终值。
  回落比为终值除以峰值，主题切换次数按单种策略统计。低于时钟精度的样本可能为零。
- **U7** reports classification and KLHP1 encode/decode/restore separately.
  Common timings cover observation batches of 100 frames in alternating
  order. Arm p50 values are per-frame batch averages. With Δ = ON − OFF
  in ns, overhead is 100 × Δ / OFF and cost is Δ / recorded events.
  Small differences can be noisy or negative.
  路径分类和状态往返单独报告。观测开关交替测量，每批 100 帧。
  两组 p50 按批折算为单帧。开销百分比以关闭组为基准，每事件成本为耗时差除以事件数。

`--sanitize-mem` runs `kova run --sanitize=mem` each round. Use it for
correctness checks. RSS includes compilation in this mode. Release RSS
comes from /usr/bin/time on macOS or Linux and excludes compilation.
内存检查模式每轮重新调用编译器，峰值内存包含编译开销。性能比较请用发布模式。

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
