# DXUP benchmarks

Two runners measure what a change to DXUP costs on the CPU and on the GPU, and
write the numbers to a JSONL file that the tools here gate.

- `dxup_bench.exe` - the `cpu`, `gpu`, `hitch` and `vendor` groups: a draw, a
  bind, a constant update, a render target switch, a pipeline lookup, a frame
  loop with the GPU pipelined behind it, and what a barrier batch costs on this
  driver. Each suite records its metric ids through `bench_common.h`, with the
  device drained between samples.
- `dxup_bench_d3d9.exe` - the `translate` group: Direct3D 9 and 8 paths, whose
  fixed-function model DXUP translates into Direct3D 12 shaders and pipelines.

Every number is in milliseconds per operation, pass, frame or switch. The
median is the headline, the 1% low is what a player feels, and the hitch count
per thousand samples is the stutter the median hides.

## Running

Windows PowerShell:

```
.\run_benchmarks.ps1 -Build -Repeat 3 -Samples 7
.\run_benchmarks.ps1 -Build -Label after-rtbatching -Baseline artifacts\benchmarks\before-rtbatching
.\run_benchmarks.ps1 -Group cpu                  # one group, quicker
.\run_benchmarks.ps1 -Label baseline -UpdateBaseline
.\run_benchmarks.ps1 -Help
```

The script stages `artifacts\benchmarks\<label>\native` (Windows' Direct3D next
to the executables) and `...\dxup` (DXUP's `d3d11.dll`, `dxgi.dll`, `d3d9.dll`,
`d3d8.dll`, `ddraw.dll` next to the same executables), runs the repetitions with
the two implementations interleaved and the order alternated, and keeps every
log and results file under the label. By hand:

```
copy /y build\src\tests\dxup_bench.exe artifacts\benchmarks\native\
set DXUP_BENCH_IMPL=native
artifacts\benchmarks\native\dxup_bench.exe --out=results-native.jsonl --samples=7
```

Repeat with DXUP's DLLs in the directory and `DXUP_BENCH_IMPL=dxup`.
`DXUP_ADAPTER` selects a DXUP adapter by part of its name, or `warp`.

## The tools

| tool | what it does | exit codes |
|---|---|---|
| `bench_coverage.py --manifest bench_manifest.json --results FILE...` | every platform must have every metric id the manifest names; names each missing one under its area, and warns on too few samples, a spread above the noise budget or a metric that measured 0 | 0 covered, 1 incomplete, 2 usage or unreadable input |
| `bench_compare.py --baseline PATH... --current PATH...` | compares per implementation and metric under each metric's own policy, combines repetitions, and refuses to guess | 0 no regression, 1 a regression or a missing metric, 2 unusable data or usage error |
| `run_benchmarks.ps1` | stages, runs, then calls both and reports their verdicts | 0 every verdict passed, 1 a verdict failed, 2 aborted |

`--strict` turns coverage warnings into a failure. `--markdown` writes the
comparison table, `--json` either tool's report. A PATH is a `.jsonl` file or a
directory searched recursively for `*.jsonl`.

The comparison refuses data that cannot support a verdict: a metric that
measured 0, a spread above `--fail-on-noise` (10% by default), fewer
repetitions than `--min-repetitions`, another vendor or device id, another
driver, a schema other than `dxup-bench/1`. That is the 2: a run from another
machine or a busy minute is not a regression and not a win.

For frame metrics (`frames: true`) the 1% low is gated like the median and the
hitch count per thousand has an absolute tolerance of 1.0, so no change can buy
a better average with worse stutter.

## Baselines

A baseline is valid only on the hardware and driver it was recorded on. Both
are written into the results file, and `bench_compare.py` fails with exit 2
when they differ; `--allow-vendor-mismatch` and `--allow-driver-mismatch` exist
for the deliberate case only (a driver update measured before and after). A
baseline recorded on another GPU is not a baseline, it is another experiment:
record a new one with `-UpdateBaseline` on the machine you will measure on.
