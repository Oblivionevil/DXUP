# DXUP benchmarks

Two runners measure what a change to DXUP costs and write the numbers to a JSONL
file that the tools here gate.

- `dxup_bench.exe` - the `cpu`, `gpu`, `hitch` and `vendor` groups: a draw, a
  bind, a constant update, a render target switch, a pipeline lookup, a frame
  loop with the GPU pipelined behind it, what a barrier batch costs on this
  driver. Each suite records the metric ids the manifest names.
- `dxup_bench_d3d9.exe` - the `translate` group: Direct3D 9 and 8 paths, whose
  fixed-function model DXUP translates into shaders and pipelines.

## Running, from the repository root in Windows PowerShell

```powershell
.\run_benchmarks.ps1 -Build -Repeat 3 -Samples 7
.\run_benchmarks.ps1 -Build -Label after-rt -Baseline artifacts\benchmarks\before-rt
.\run_benchmarks.ps1 -Group cpu -Suite draw      # one group or suite: quicker
.\run_benchmarks.ps1 -Label baseline -UpdateBaseline
.\run_benchmarks.ps1 -Help
```

The script stages `artifacts\benchmarks\<label>\native` (Windows' Direct3D next
to the executables) and `...\dxup` (DXUP's `d3d11.dll`, `dxgi.dll`, `d3d9.dll`,
`d3d8.dll`, `ddraw.dll`), runs the repetitions with the implementations
interleaved and the order rotated, and keeps every log and result under the
label. It refuses to stage a DXUP run without the wrapper that executable loads:
a Direct3D 9 run without `d3d9.dll` would measure Windows' runtime and be
labelled dxup, so that is an error naming `-Denable_ddraw=true`, not a note.

One run by hand, the way the script does it:

```powershell
$dir = Join-Path $PWD 'artifacts\benchmarks\native'
New-Item -ItemType Directory -Force -Path $dir | Out-Null
Copy-Item build\src\tests\dxup_bench.exe $dir -Force
$env:DXUP_BENCH_IMPL = 'native'
& (Join-Path $dir 'dxup_bench.exe') "--out=$dir\results.jsonl" --samples=7
```

The DXUP run is the same with DXUP's DLLs copied in, another `--out` and
`$env:DXUP_BENCH_IMPL = 'dxup'`; `DXUP_ADAPTER` picks an adapter by name, or `warp`.

## The tools

| tool | what it does | exit codes |
|---|---|---|
| `bench_coverage.py --manifest bench_manifest.json --results FILE...` | every required platform must have every metric id the manifest names; prints each missing one under its area and flags too few samples, a spread above the budget, or a metric that measured nothing | 0 covered, 1 incomplete, 2 usage or unreadable input |
| `bench_compare.py --baseline PATH... --current PATH...` | compares per implementation and metric under each metric's policy, combines repetitions, refuses to guess | 0 no regression, 1 a regression or a missing metric, 2 unusable data or usage error |
| `run_benchmarks.ps1` | stages, runs, then calls both and reports their verdicts | 0 every verdict passed, 1 a verdict failed, 2 aborted |

`--strict` turns coverage findings into a failure. `--only ID...` restricts the
comparison to named ids; the script passes it for a `-Group`/`-Suite` run and
prints how many ids it left out. `--markdown` writes the table, `--json` either
report. A PATH is a `.jsonl` file or a directory searched for `*.jsonl`.

The comparison refuses data that cannot support a verdict: a metric that measured
0 or not a finite number, a spread or between-repetition spread above
`--fail-on-noise` (10% by default; coverage now uses the same 10% it used to call
20%), fewer repetitions than `--min-repetitions` (the script passes `-Repeat`),
another vendor or device id, another driver, a `d3d9.dll` that went from DXUP's to
Windows' own, a release baseline against a debug build, another commit, a changed
metric policy, a side that mixes GPUs. That is the 2: another machine, another
build or a busy minute is not a verdict. The four `--allow-*` switches exist for
the deliberate case only.

For frame metrics (`frames: true`) the 1% low is gated like the median, and the
hitch count per thousand has a tolerance of two samples' worth,
`max(1, 2000/count)`: a rate moves in steps of `1000/count`, so one outlier must
not read as a regression. The table carries both spreads, `spread %` inside a
repetition and `between %` across them.

## Baselines

A baseline is valid only on the hardware, driver, build and commit it was recorded
on; all of them are written into the results file and gated. A different commit
needs `--allow-commit-mismatch`, which the script passes and prints when the
baseline came from another commit. A baseline from another GPU is another
experiment: record a new one with `-UpdateBaseline` on the machine you measure on.
