# Virtual list text measurement

[The desktop activity log](../examples/business_desktop/activity.kova) measures
100,000 immutable event strings once on load. Only the caller builds or mutates
the list and its prefix tree. Scrolling only reads the resulting layout.

```kova
import x.ui.surfaces.line_layout.{measure_rows, measure_rows_serial}

// texts is an owned Vec[String]. Borrow it anew if dispatch fails.
let heights = measure_rows(texts.as_slice(), 62, 20.0) catch {
    measure_rows_serial(texts.as_slice(), 62, 20.0)
}
defer heights.drop()
let _ = list.prepend_items(keys.as_slice(), heights.as_slice())
```

`measure_rows` is synchronous and may use four workers. Keep the input alive
until it returns. The caller owns the result and decides whether to retry,
report an error or retain the last good layout. Retry only while the work is
still wanted. A serial retry still needs room for the output vector. The
desktop process uses this at startup. Reflowing a large document during input
should run off the UI thread and publish through a live owner.

The estimator counts graphemes with the framework's streaming boundary rules.
A wide leading scalar occupies two columns. Other clusters, including tabs,
use one. LF, CR and CRLF each force a new line. Empty text reserves one line,
and a viewport narrower than a cluster still fits that cluster. Supply a
positive finite line height. Use the paragraph shaper for actual proportional
font metrics, shaping, and language-specific line breaking.

## Execution and sizing

- The same `@no_suspend` row kernel runs in both modes. It reads UTF-8 through
  `String.as_bytes()`. Its only captures are column count and line height.
  Workers never access the UI graph, a font cache, PAL or a list handle.
- The public experimental `std.iter.par.par_map_into` fills 64-row chunks in
  disjoint initialized slots. Scratch is limited to 64 KiB per active chunk.
  Join precedes publication. Failure drops the private output. M13 reports
  W0113 for the experimental APIs, including for this package.
- Below 2,048 rows the list stays serial. A 32-row sample skips a full scan
  for tiny strings. The remaining gate requires 512 KiB of input work,
  ignoring rows shorter than 8 bytes and capping each row at 512 bytes.
  Missing sparse long rows can select serial execution without changing
  any height. One huge row cannot use multiple workers.
- In the first sweep 4,096 activity rows improved with four workers. Under
  load the same batch took 2.70 ms against 1.90 ms serial, and 8,192 rows
  also lost. The conservative threshold admits the 16,384-row batch. Even
  100,000 one-byte rows were faster serially.
- `measure_rows_parallel` requests an explicit worker count and reports
  dispatch errors. Use it to measure a target machine. `measure_rows_serial`
  avoids task creation entirely. A successful parallel call gives the same
  order and height bits regardless of how many workers actually ran.

## Reproduce

Use the matching M13 compiler and SDK from the UI checkout root.

```sh
kova run tests/pure_kova/test_grapheme_decode.kova --verify-llvm --sanitize=mem
kova run tests/pure_kova/test_line_layout.kova --verify-llvm --sanitize=mem
kova run tests/pure_kova/test_parallel_line_layout.kova --verify-llvm --sanitize=mem
kova run examples/business_desktop/test_activity.kova --verify-llvm
kova build examples/business_desktop/bench_line_layout.kova --release --verify-llvm -o /tmp/bench-layout
for i in 1 2 3; do /tmp/bench-layout > "/tmp/layout-$i.csv"; done
```

The CSV contains workload, row count, run index and elapsed nanoseconds for
serial, forced four-worker and adaptive execution. Each run uses two warmups
and 20 measured repetitions per size. Serial and forced alternate order.
Adaptive runs third. The monotonic clock includes output allocation, dispatch
and join. It excludes sample arena creation, comparison, teardown, prefix
indexing and drawing. Every output is compared bitwise to serial. Long CPU
batches can trigger carrier stall warnings. These timings describe batch
layout and do not measure frame time or first paint.

```sh
python3 - <<'PY'
import csv
import statistics
from collections import defaultdict
from pathlib import Path

groups = defaultdict(list)
for i in range(1, 4):
    with Path(f"/tmp/layout-{i}.csv").open() as src:
        rows = list(csv.reader(src))
    assert len(rows) == 220
    for kind, count, run, *times in rows:
        assert 2 <= int(run) <= 21 and len(times) == 3
        groups[kind, int(count)].append(tuple(map(int, times)))
assert len(groups) == 11
for name, samples in groups.items():
    assert len(samples) == 60
    print(*name, *(round(statistics.median(col) / 1e6, 4) for col in zip(*samples)))
PY
```

### Reference run on macOS arm64

Apple M2 Max, UI layout revision `6862644`, benchmark revision `d65964a`.
Compiler SHA-256 `7817d79e93598a76d49a48c2b1773d44c61fc78af2204788b218569fed4c780b`.
Release binary SHA-256 `76437c7691714baca116ff71ce57649d92edaa9f97c68a8371dcc6204f8fe75a`.
Medians in ms over 60 repetitions per workload. The 660 triples passed bitwise checks.

| Input | Serial | Forced 4 | Adaptive |
|---|---:|---:|---:|
| Activity 64 | 0.021 | 0.078 | 0.021 |
| Activity 1,024 | 0.340 | 0.602 | 0.332 |
| Activity 4,096 | 1.393 | 2.818 | 1.664 |
| Activity 8,192 | 3.231 | 6.651 | 3.291 |
| Activity 16,384 | 7.876 | 3.421 | 4.347 |
| Activity 100,000 | 111.404 | 17.315 | 20.556 |
| One-byte 100,000 | 1.212 | 5.638 | 0.977 |

Other builds heavily contended for CPU during this run (one-minute load
average 149–154 on 12 logical CPUs). The large serial outlier and the
spread between the two serial paths at 4,096 rows illustrate the noise.
Do not project the ratios onto idle hardware. Repeat the sweep at target
load before tuning the gate or setting a latency budget.
