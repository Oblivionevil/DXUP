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
| `bench_coverage.py --manifest bench_manifest.json --results FILE...` | every required platform must have every metric id the manifest names; prints each missing one under its area, flags a thin or empty metric, and names the ids whose gated statistic did not repeat | 0 covered, 1 incomplete, 2 usage or unreadable input |
| `bench_compare.py --baseline PATH... --current PATH...` | compares per implementation and metric under each metric's policy, combines repetitions, refuses to guess | 0 no regression (ungateable metrics within the threshold), 1 a regression or a missing metric, 2 unusable data or usage error, 3 too many metrics ungateable |
| `run_benchmarks.ps1` | stages, runs, then calls both and reports their verdicts | 0 every verdict passed, 1 a verdict failed, 2 aborted |

`--strict` turns coverage data faults into a failure: too few samples, a missing
`count` or `median`, a metric that measured nothing. A statistic that did not
repeat is not one of those, and never fails coverage. `--only ID...` restricts
the comparison to named ids; the script passes it for a `-Group`/`-Suite` run and
prints how many ids it left out. `--markdown` writes the table, `--json` either
report. A PATH is a `.jsonl` file or a directory searched for `*.jsonl`.

## Verdicts

Four outcomes, kept apart so the gate stays worth reading.

| outcome | exit | meaning |
|---|---|---|
| PASS | 0 | no regression outside the tolerances; any metric that could not be gated is named, within the noise threshold below |
| FAIL | 1 | a regression was found, or a metric the baseline has is missing from the current run |
| UNUSABLE | 2 | the data support no verdict at all: another GPU, driver, processor, build or commit, a changed metric policy, a side that mixes GPUs, a metric that measured 0 or nothing finite |
| UNGATEABLE | 3 | no regression, but more than `--max-ungateable-pct` of the compared metrics could not be gated |

The order matters when a run holds several at once: a regression is a verdict, so
it is the outcome whatever else the file contains, and the other two are reported
beside it.

The metric policy - direction, tolerance, floor, whether it is a frame series -
is recorded in every result line and compared: a change since the baseline is
unusable data, and there is no override for it. The hardware, driver, processor,
build and commit gates each have an `--allow-*` switch for the deliberate case
only; exit 2 means another machine, another build or a busy minute, which is not
a verdict.

An ungateable metric on its own is reported and does not fail the run: one flaky
metric must not train people to ignore the gate. The share is what fails.
`--max-ungateable-pct` defaults to 25 because a full run holds some forty ids per
implementation: a quarter of them can be unmeasurable before the table stops
meaning anything, and the ordinary one or two stay a pass. A run above it is a
systemic noise problem and fails loudly as UNGATEABLE.

## Noise: judge the statistic, not the distribution

A metric is gateable when the statistic the comparison reads from it repeats, not
when its distribution is narrow. `spreadPct` is the standard deviation of the
sample set over its mean: a bimodal frame series - exactly what the hitch suites
measure - makes it large by construction while every frame of it repeats. What is
gated, and so what has to repeat, is:

- the **median**, for a per-call metric (`frames: false`);
- the **1% low** and the **hitch rate**, for a frame series (`frames: true`).

With two or more repetitions the judgement is the agreement of those statistics
between the repetitions (their deviation from their median, as a share of it, or
in per-1000 steps for a hitch rate). With one repetition the median falls back to
its within-run spread, and the 1% low and the hitch rate have nothing recorded to
be judged on, so the metric is reported as ungateable instead of being passed or
clamped to a number.

The budget is 10% for an entry that does not state one. An entry that is
legitimately more variable says so in `bench_manifest.json`:

```json
{ "id": "hitch.streaming", "metrics": ["hitch.streaming.frame_ms"], "noisePct": 15 }
```

Both tools honour it. Set the number from a re-measurement on the reference
machine, never to make a run pass.

A hitch rate is held to its own quantisation, `max(1, 2000/count)` per 1000
samples rather than a percentage: the rate moves in steps of `1000/count`, so one
ordinary outlier must not read as a regression, and a share of a near-zero count
is meaningless.

The table carries `spread %` (inside one repetition: the distribution's width),
`between %` (the median across repetitions) and `noise`, which is the statistic the
gate reads against its budget - `median 1.2/10`, `1% low 0.4/10`, `hitch 3.3/6.7`.
The first two are percentages, a hitch reading is per 1000 samples. The frame
metrics of the table also gate the 1% low like the median, and their hitch count
per thousand has the tolerance above: one outlier must not read as a regression.

## Baselines

A baseline is valid only on the hardware, driver, build and commit it was recorded
on; all of them are written into the results file and gated. A different commit
needs `--allow-commit-mismatch`, which the script passes and prints when the
baseline came from another commit. A baseline from another GPU is another
experiment: record a new one with `-UpdateBaseline` on the machine you measure on.
