"""Compares two benchmark result sets and decides whether a difference is real.

  python bench_compare.py --baseline PATH [PATH ...] --current PATH [PATH ...]
                          [--manifest PATH] [--only ID [ID ...]] [--tol-scale 1.0]
                          [--allow-vendor-mismatch] [--allow-driver-mismatch]
                          [--allow-cpu-mismatch]
                          [--allow-build-mismatch] [--allow-commit-mismatch]
                          [--min-repetitions 1] [--fail-on-noise 10]
                          [--max-ungateable-pct 25]
                          [--json OUT] [--markdown OUT]

A PATH is a .jsonl results file or a directory searched recursively for *.jsonl.
Results are grouped by implementation (native or dxup) and, inside a group, by
metric id; the repetitions of one id, each from its own file, are combined
before the comparison, so a single lucky run cannot decide a verdict.

A metric is gateable when the statistic this comparison actually reads from it
repeats, never because its distribution is narrow. For a per-call metric that
statistic is the median; for a frame series it is the 1% low and the hitch rate,
and a bimodal frame series - what a hitch suite measures - is wide by
construction while every frame of it repeats. With two or more repetitions the
judgement is the agreement of the gated statistic between them; with one, the
median falls back to the within-run spread and the 1% low and hitch rate have
nothing to be judged on, which makes the metric ungateable, not unusable.

Four outcomes, kept apart so the gate stays worth reading:

  PASS        no regression outside the tolerances. Files that could not be
              gated are named; they are only a failure when there are too many
              of them (below).
  FAIL (1)    a regression was found, or a metric the baseline has is missing
              from the current run.
  UNUSABLE (2)  the data cannot support a verdict at all: another GPU, driver,
              processor, build or commit, a changed metric policy, a side that
              mixes GPUs, a metric that measured nothing.
  UNGATEABLE (3)  no regression, but more than --max-ungateable-pct of the
              compared metrics could not be gated. One flaky metric must not
              block a verdict; a systemic noise problem must fail loudly and
              this is the outcome that says so. 25% is the default because a
              run of the suite has some forty ids per implementation: at 25%
              ten of them can be unmeasurable before nobody can read the table,
              and a metric or two - which is the ordinary case - stays a pass.
"""
import argparse
import json
import math
import os
import statistics
import sys

try:
    # The noise vocabulary is defined once, in bench_coverage.py: the default
    # budget, the statistic each kind of metric gates, the hitch rate's
    # quantisation and the manifest itself. Coverage and the comparison can
    # never disagree about what "repeatable" means.
    from bench_coverage import InputError as CoverageInputError
    from bench_coverage import (DEFAULT_NOISE_PCT, hitch_tolerance, instability,
                                read_manifest as read_manifest_contract,
                                stability_judgements)
except ImportError:
    sys.stderr.write('bench_compare: bench_coverage.py has to sit next to this script: '
                     'the noise vocabulary and the manifest reader are defined there.\n')
    raise SystemExit(2)

RESULTS_SCHEMA = 'dxup-bench/1'
MANIFEST_SCHEMA = 'dxup-bench-manifest/1'
DEFAULT_FAIL_ON_NOISE = DEFAULT_NOISE_PCT
DEFAULT_UNGATEABLE_PCT = 25.0
D3D9_TAG = '[d3d9: '
VERDICT_REGRESSION = 'REGRESSION'
VERDICT_OK = 'ok'
VERDICT_UNUSABLE = 'unusable'
VERDICT_UNGATEABLE = 'ungateable'
VERDICT_NEW = 'new'
VERDICT_MISSING = 'missing'
RANK = {VERDICT_REGRESSION: 0, VERDICT_OK: 1, VERDICT_NEW: 2, VERDICT_MISSING: 3,
        VERDICT_UNGATEABLE: 4, VERDICT_UNUSABLE: 5}
SHORT_STATISTIC = {'median': 'median', 'worst1Pct': '1% low', 'hitchesPer1000': 'hitch'}


class InputError(Exception):
    """A file that cannot be read as benchmark results."""


def read_json_lines(path):
    try:
        with open(path, 'r', encoding='utf-8') as handle:
            lines = handle.readlines()
    except OSError as error:
        raise InputError('%s: cannot read: %s' % (path, error))
    for number, line in enumerate(lines, 1):
        text = line.strip()
        if not text:
            continue
        try:
            record = json.loads(text)
        except ValueError as error:
            raise InputError('%s:%d: not JSON: %s' % (path, number, error))
        if not isinstance(record, dict):
            raise InputError('%s:%d: not a JSON object' % (path, number))
        yield path, number, record


def collect_paths(paths):
    """Every results file named by `paths`, directories searched recursively."""
    files = []
    for path in paths:
        if os.path.isdir(path):
            found = []
            for root, _, names in os.walk(path):
                for name in sorted(names):
                    if name.endswith('.jsonl'):
                        found.append(os.path.join(root, name))
            if not found:
                raise InputError('%s: no *.jsonl results under this directory' % path)
            files.extend(sorted(found))
        elif os.path.isfile(path):
            files.append(path)
        else:
            raise InputError('%s: no such file or directory' % path)
    return files


def split_driver(driver):
    """(version, the d3d9.dll path the run loaded) from an adapter driver string.

    The Direct3D 9 runner appends which d3d9.dll answered. That path is
    evidence, not noise: a run that loaded Windows' d3d9.dll measured Windows'
    runtime whatever DXUP_BENCH_IMPL said, so it is classified instead of
    stripped.
    """
    text = driver or ''
    start = text.find(D3D9_TAG)
    if start < 0:
        return text.strip(), None
    end = text.find(']', start)
    path = text[start + len(D3D9_TAG):end if end >= 0 else len(text)].strip()
    return text[:start].strip(), path or None


def module_kind(path):
    """'system' for Windows' own d3d9.dll, 'staged' for one beside the runner."""
    if not path:
        return None
    windows = os.environ.get('WINDIR') or os.environ.get('SystemRoot') or 'C:\\Windows'
    home = windows.replace('\\', '/').rstrip('/').lower()
    normal = path.replace('\\', '/').lower()
    return 'system' if normal.startswith(home + '/') else 'staged'


def read_side(paths):
    """Metric appearances keyed by (impl, id), each carrying its run line."""
    metrics = {}
    for path in paths:
        run = None
        for source, number, record in read_json_lines(path):
            schema = record.get('schema')
            if schema == MANIFEST_SCHEMA:
                continue
            if schema != RESULTS_SCHEMA:
                raise InputError('%s:%d: schema %r is not %s'
                                 % (source, number, schema, RESULTS_SCHEMA))
            kind = record.get('kind')
            if kind == 'run':
                run = record
                impl = record.get('impl') or 'unknown'
                if impl == 'unknown':
                    raise InputError('%s:%d: run line without an impl '
                                     '(DXUP_BENCH_IMPL unset)' % (source, number))
                continue
            if kind != 'metric':
                continue
            if run is None:
                raise InputError('%s:%d: metric %r has no run line; the implementation '
                                 'it belongs to is unknown'
                                 % (source, number, record.get('id')))
            ident = record.get('id')
            if not ident:
                raise InputError('%s:%d: metric line without an id' % (source, number))
            impl = run.get('impl') or 'unknown'
            if impl == 'unknown':
                raise InputError('%s:%d: metric %r follows a run line without an impl'
                                 % (source, number, ident))
            appearance = dict(record)
            appearance['file'] = source
            # The metric line has no hardware of its own: it inherits the run
            # line that opened the file, which is what the gates read. Every
            # field a gate compares belongs in this list: `cpu` was left out once
            # and the processor gate could never fire, both sides reading
            # 'unknown' by construction.
            version, module = split_driver(run.get('driver'))
            appearance['driverVersion'] = version
            appearance['d3d9Path'] = module
            appearance['d3d9Module'] = module_kind(module)
            for field in ('vendor', 'vendorId', 'deviceId', 'commit', 'build', 'started',
                          'cpu'):
                appearance[field] = run.get(field)
            metrics.setdefault((impl, ident), []).append(appearance)
    return metrics


# Calibrated tolerances, filled from the manifest before any metric is compared.
MANIFEST_TOLERANCE = {}


def tolerance_pct(ident, recorded):
    """The tolerance this entry was calibrated to, else the one the suite recorded."""
    return MANIFEST_TOLERANCE.get(ident, recorded)


REQUIRED_NUMBERS = ('median', 'spreadPct', 'worst1Pct', 'hitchesPer1000', 'tolPct', 'floor')


def numeric(record, field):
    value = record.get(field)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def broken_fields(appearances):
    """The fields a metric line cannot be judged on, named for the report."""
    broken = set()
    for appearance in appearances:
        for field in REQUIRED_NUMBERS:
            value = appearance.get(field)
            if isinstance(value, bool) or not isinstance(value, (int, float)):
                broken.add('%s missing' % field)
            elif not math.isfinite(float(value)):
                broken.add('%s not a finite number' % field)
        count = appearance.get('count')
        if isinstance(count, bool) or not isinstance(count, (int, float)) or count <= 0:
            broken.add('count missing or 0')
    return sorted(broken)


def combine(appearances, noise_pct):
    """One metric from its repetitions: per-file medians, both spreads, hitches
    pooled, and how repeatable the statistic this comparison gates is."""
    first = appearances[0]
    per_file = {}
    for appearance in appearances:
        per_file.setdefault(appearance['file'], []).append(appearance)

    file_medians = {}
    file_lows = {}
    for name, group in per_file.items():
        medians = [value for value in (numeric(a, 'median') for a in group)
                   if value is not None]
        if medians:
            file_medians[name] = statistics.median(medians)
        lows = [value for value in (numeric(a, 'worst1Pct') for a in group)
                if value is not None]
        if lows:
            file_lows[name] = statistics.median(lows)

    medians = sorted(file_medians.values())
    median = statistics.median(medians) if medians else None
    between = None
    if median is not None and median > 0 and len(medians) > 1:
        # How far the repetitions disagree with each other: the variance a
        # repetition exists to catch, and the one a pooled spread cannot show.
        between = max(abs(value - median) for value in medians) * 100.0 / median
    spreads = [value for value in (numeric(a, 'spreadPct') for a in appearances)
               if value is not None]
    hitches = sum(int(a.get('hitches') or 0) for a in appearances)
    counts = sum(int(a.get('count') or 0) for a in appearances)
    tolerance = numeric(first, 'tolPct')
    floor = numeric(first, 'floor')
    frames = bool(first.get('frames'))
    return {
        'id': first['id'], 'suite': first.get('suite', ''), 'unit': first.get('unit', ''),
        'dir': first.get('dir', 'lower'),
        'tolPct': tolerance if tolerance is not None else 0.0,
        'floor': floor if floor is not None else 0.0,
        'frames': frames,
        'median': median,
        'worst1Pct': statistics.median(sorted(file_lows.values())) if file_lows else None,
        'withinSpreadPct': max(spreads) if spreads else None,
        'betweenSpreadPct': between,
        'hitchesPer1000': (1000.0 * hitches / counts) if counts else None,
        'count': counts,
        'repetitions': len(per_file),
        'files': sorted(per_file),
        # The noise budget this id is held to (its manifest entry, or the tool's
        # default) and the judgement of every statistic the gate reads.
        'noisePct': noise_pct,
        'stability': stability_judgements(appearances, frames, noise_pct,
                                          first.get('unit', '')),
        'broken': broken_fields(appearances),
        'hardware': sorted({(a.get('vendor') or 'unknown', a.get('vendorId'),
                             a.get('deviceId')) for a in appearances}, key=str),
        'drivers': sorted({(a['driverVersion'], a['d3d9Module']) for a in appearances},
                          key=str),
        'builds': sorted({a.get('build') or 'unknown' for a in appearances}),
        'cpus': sorted({a.get('cpu') or 'unknown' for a in appearances}),
        'commits': sorted({a.get('commit') or 'unknown' for a in appearances}),
    }


def hex_id(value):
    return '0x%04X' % value if isinstance(value, int) and not isinstance(value, bool) else 'unknown'


def tuple_text(key):
    return '%s %s:%s' % (key[0], hex_id(key[1]), hex_id(key[2]))


def driver_text(key):
    version, module = key
    if module is None:
        return version
    return '%s [d3d9 %s]' % (version, module)


def side_problems(metrics, arguments):
    """A side recorded on more than one GPU is not a baseline, whatever the flags.

    Checked over every run line of the side, not over the first appearance of a
    metric: a directory holding two GPUs' files was accepted before because the
    first file decided the verdict for all of them.
    """
    found = {}
    for (impl, _), appearances in metrics.items():
        for appearance in appearances:
            key = (appearance.get('vendor') or 'unknown', appearance.get('vendorId'),
                   appearance.get('deviceId'))
            found.setdefault(impl, set()).add(key)
    reasons = {}
    for impl, keys in found.items():
        if len(keys) > 1:
            listed = ', '.join(sorted(tuple_text(key) for key in keys))
            if arguments.allow_vendor_mismatch:
                reasons.setdefault(impl, []).append(
                    'this side mixes %d GPUs (%s); --allow-vendor-mismatch was given, '
                    'but a mixed side is not a baseline' % (len(keys), listed))
            else:
                reasons.setdefault(impl, []).append(
                    'this side mixes %d GPUs: %s' % (len(keys), listed))
    return reasons


def policy_changes(baseline, current):
    changed = []
    for field in ('dir', 'tolPct', 'floor', 'frames'):
        if baseline[field] != current[field]:
            changed.append('%s %s -> %s' % (field, show_value(baseline[field]),
                                            show_value(current[field])))
    return changed


def show_value(value):
    if isinstance(value, bool):
        return 'true' if value else 'false'
    if isinstance(value, float):
        return '%.6g' % value
    return str(value)


def worse_than(value, reference, tolerance, floor, higher_is_better):
    """True when `value` is a regression against `reference` under the policy."""
    if higher_is_better:
        return value < reference * (1.0 - tolerance) and (reference - value) > floor
    return value > reference * (1.0 + tolerance) and (value - reference) > floor


def better_than(value, reference, tolerance, floor, higher_is_better):
    if higher_is_better:
        return value > reference * (1.0 + tolerance) and (value - reference) > floor
    return value < reference * (1.0 - tolerance) and (reference - value) > floor


def delta_pct(baseline, current):
    return (current - baseline) * 100.0 / baseline if baseline else None


def gate_regression(baseline_value, current_value, tolerance, floor, higher_is_better):
    """(regressed, improved) for one gate of a compared metric."""
    return (worse_than(current_value, baseline_value, tolerance, floor, higher_is_better),
            better_than(current_value, baseline_value, tolerance, floor, higher_is_better))


def compare_metric(impl, ident, baseline, current, arguments, side_reasons):
    """The row for one metric present on both sides, with its verdict."""
    within = [value for value in (baseline['withinSpreadPct'], current['withinSpreadPct'])
              if value is not None]
    between = [value for value in (baseline['betweenSpreadPct'],
                                   current['betweenSpreadPct']) if value is not None]
    row = {
        'impl': impl, 'id': ident, 'suite': current['suite'], 'unit': current['unit'],
        'dir': current['dir'], 'tolPct': current['tolPct'], 'floor': current['floor'],
        'frames': current['frames'],
        'baseline': baseline['median'], 'current': current['median'],
        'delta': None, 'deltaPct': None,
        'baselineLow1Pct': baseline['worst1Pct'], 'currentLow1Pct': current['worst1Pct'],
        'low1PctDeltaPct': None,
        'withinSpreadPct': max(within) if within else None,
        'betweenSpreadPct': max(between) if between else None,
        'baselineSpreadPct': baseline['withinSpreadPct'],
        'currentSpreadPct': current['withinSpreadPct'],
        'baselineBetweenSpreadPct': baseline['betweenSpreadPct'],
        'currentBetweenSpreadPct': current['betweenSpreadPct'],
        'baselineHitchesPer1000': baseline['hitchesPer1000'],
        'currentHitchesPer1000': current['hitchesPer1000'],
        'hitchTolerancePer1000': None,
        'hitchSamples': None,
        'noiseBudgetPct': current['noisePct'],
        'stability': current['stability'],
        'baselineStability': baseline['stability'],
        'currentStability': current['stability'],
        'repetitions': min(baseline['repetitions'], current['repetitions']),
        'reasons': [], 'ungateable': [], 'gates': [], 'tradeOffs': [], 'notes': [],
        'verdict': VERDICT_OK,
    }
    if baseline['median'] is not None and current['median'] is not None:
        row['delta'] = current['median'] - baseline['median']
        row['deltaPct'] = delta_pct(baseline['median'], current['median'])
    if baseline['worst1Pct'] is not None and current['worst1Pct'] is not None:
        row['low1PctDeltaPct'] = delta_pct(baseline['worst1Pct'], current['worst1Pct'])

    # A side-level fault (two GPUs in one side) condemns every metric it touches.
    row['reasons'].extend(side_reasons.get('baseline', []))
    row['reasons'].extend(side_reasons.get('current', []))

    # Unusable data first: a verdict from another GPU, another driver, another
    # build would be a claim the numbers cannot support. A wide distribution is
    # not one of these - that is judged per statistic below, because the width
    # of a frame series says nothing about whether the gate can read it.
    for side, metric in (('baseline', baseline), ('current', current)):
        for field in metric['broken']:
            row['reasons'].append('%s: %s' % (side, field))
        if metric['median'] == 0.0:
            row['reasons'].append('%s median is 0: the metric measured nothing' % side)
        if metric['frames'] and metric['worst1Pct'] == 0.0:
            # A frame series whose slowest samples are 0 also means the timer
            # answered nothing; a 0 there would read as a 1% low win.
            row['reasons'].append('%s 1%% low is 0: the frame timer answered nothing'
                                  % side)
        if metric['repetitions'] < arguments.min_repetitions:
            row['reasons'].append('%s has %d repetition(s) < %d required'
                                  % (side, metric['repetitions'],
                                     arguments.min_repetitions))
        if len(metric['drivers']) > 1 and not arguments.allow_driver_mismatch:
            row['reasons'].append('%s was recorded on %d drivers: %s'
                                  % (side, len(metric['drivers']),
                                     ', '.join(driver_text(key) for key in metric['drivers'])))

    changed = policy_changes(baseline, current)
    if changed:
        # The policy is part of the measurement. A refactor that drops frames or
        # reorders the direction must not silently delete a gate on a stored
        # baseline, so a difference is fatal and there is no override for it.
        row['reasons'].append('metric policy changed since the baseline: %s'
                              % ', '.join(changed))

    if len(baseline['hardware']) == 1 and len(current['hardware']) == 1:
        if baseline['hardware'] != current['hardware'] and not arguments.allow_vendor_mismatch:
            row['reasons'].append('vendor mismatch: baseline %s, current %s'
                                  % (tuple_text(baseline['hardware'][0]),
                                     tuple_text(current['hardware'][0])))
    if len(baseline['drivers']) == 1 and len(current['drivers']) == 1:
        if baseline['drivers'] != current['drivers'] and not arguments.allow_driver_mismatch:
            row['reasons'].append('driver mismatch: baseline %s, current %s'
                                  % (driver_text(baseline['drivers'][0]),
                                     driver_text(current['drivers'][0])))
    if baseline['cpus'] != current['cpus'] and not arguments.allow_cpu_mismatch:
        row['reasons'].append('cpu mismatch: baseline %s, current %s (a CPU-bound metric is '
                              'only comparable on the same processor; --allow-cpu-mismatch '
                              'compares anyway)'
                              % (', '.join(baseline['cpus']), ', '.join(current['cpus'])))
    if baseline['builds'] != current['builds'] and not arguments.allow_build_mismatch:
        row['reasons'].append('build mismatch: baseline %s, current %s'
                              % (', '.join(baseline['builds']),
                                 ', '.join(current['builds'])))
    if baseline['commits'] != current['commits'] and not arguments.allow_commit_mismatch:
        row['reasons'].append('commit mismatch: baseline %s, current %s '
                              '(--allow-commit-mismatch compares across commits)'
                              % (', '.join(baseline['commits']),
                                 ', '.join(current['commits'])))

    if row['reasons']:
        row['verdict'] = VERDICT_UNUSABLE
        return row

    # Gateable next, and per statistic: the median of a per-call metric, the 1%
    # low and the hitch rate of a frame series. A statistic that does not repeat
    # is not a verdict, so the metric is ungateable - a different answer from
    # unusable data, and one the run's share threshold judges.
    for side, metric in (('baseline', baseline), ('current', current)):
        for judgement in instability(metric['stability']):
            row['ungateable'].append('%s: %s' % (side, judgement['text']))
    if row['ungateable']:
        row['verdict'] = VERDICT_UNGATEABLE
        return row

    tolerance = tolerance_pct(ident, current['tolPct']) * arguments.tol_scale / 100.0
    higher_is_better = current['dir'] == 'higher'
    gates = [('median', baseline['median'], current['median'])]
    if current['frames']:
        # No change may improve one gate and worsen another silently.
        gates.append(('1% low', baseline['worst1Pct'], current['worst1Pct']))
    regressed = []
    improved = []
    for gate, base_value, cur_value in gates:
        if base_value is None or cur_value is None:
            continue
        gate_worse, gate_better = gate_regression(base_value, cur_value, tolerance,
                                                  current['floor'], higher_is_better)
        if gate_worse:
            regressed.append(gate)
        if gate_better:
            improved.append(gate)
    if current['frames']:
        samples = min(baseline['count'], current['count'])
        row['hitchSamples'] = samples
        row['hitchTolerancePer1000'] = hitch_tolerance(samples)
        if baseline['hitchesPer1000'] is not None and \
                current['hitchesPer1000'] is not None:
            change = current['hitchesPer1000'] - baseline['hitchesPer1000']
            if change > row['hitchTolerancePer1000']:
                regressed.append('hitches')
            elif change < -row['hitchTolerancePer1000']:
                improved.append('hitches')
    row['gates'] = regressed
    if regressed:
        row['verdict'] = VERDICT_REGRESSION
        if improved:
            row['tradeOffs'].append('improved %s while worsening %s'
                                    % (', '.join(improved), ', '.join(regressed)))
    return row


def format_number(value):
    if value is None:
        return '-'
    if isinstance(value, float):
        return '%.6g' % value
    return str(value)


def format_share(value):
    """A share of the metrics, one decimal: 2.5%, 23.5%, 30.0%."""
    return '%.1f' % value


def format_delta(value):
    if value is None:
        return '-'
    return '%+.6g' % value


def format_percent(value):
    if value is None:
        return '-'
    return '%+.2f' % value


HEADER = ('impl', 'id', 'baseline', 'current', 'delta', 'delta %', '1% low %',
          'spread %', 'between %', 'noise', 'verdict')


def noise_number(value):
    if value is None:
        return '-'
    if abs(value) >= 100.0:
        return '%.3g' % value
    return '%.1f' % value


def worst_judgements(row):
    """Per gated statistic, the side that came out worse - what the cell shows.

    Either side can be the one that does not repeat, so the table has to carry
    the judgement that decided the verdict; an unmeasured statistic is worse
    than a measured one, and otherwise the larger deviation over its budget.
    """
    chosen = {}
    for side in ('baselineStability', 'currentStability'):
        for judgement in row[side]:
            key = judgement['statistic']
            previous = chosen.get(key)
            if previous is None:
                chosen[key] = judgement
            elif not judgement['measured']:
                chosen[key] = judgement
            elif previous['measured'] and                     judgement['deviation'] / max(judgement['budget'], 1e-12) >                     previous['deviation'] / max(previous['budget'], 1e-12):
                chosen[key] = judgement
    return [chosen[key] for key in ('median', 'worst1Pct', 'hitchesPer1000')
            if key in chosen]


def noise_cell(row):
    """Every gated statistic's deviation against its budget, in its own terms.

    Percent of the statistic for the median and the 1% low, per 1000 samples for
    a hitch rate, which moves in those steps and cannot be a share of itself.
    """
    cells = []
    for judgement in worst_judgements(row):
        short = SHORT_STATISTIC.get(judgement['statistic'], judgement['name'])
        if not judgement['measured']:
            cells.append('%s n/a' % short)
        else:
            cells.append('%s %s/%s' % (short, noise_number(judgement['deviation']),
                                       noise_number(judgement['budget'])))
    return ' '.join(cells) if cells else '-'


def cells_for(row):
    verdict = row['verdict']
    if row['verdict'] == VERDICT_REGRESSION:
        verdict = 'REGRESSION [%s]' % ', '.join(row['gates'])
    elif row['verdict'] == VERDICT_UNGATEABLE:
        names = sorted({judgement['name']
                        for judgement in instability(worst_judgements(row))})
        verdict = 'ungateable [%s]' % ', '.join(names)
    return [row['impl'], row['id'], format_number(row['baseline']),
            format_number(row['current']), format_delta(row['delta']),
            format_percent(row['deltaPct']),
            format_percent(row['low1PctDeltaPct']) if row['frames'] else '-',
            format_number(row['withinSpreadPct']),
            format_number(row['betweenSpreadPct']), noise_cell(row), verdict]


def render_table(rows):
    body = [cells_for(row) for row in rows]
    widths = [max([len(HEADER[i])] + [len(line[i]) for line in body])
              for i in range(len(HEADER))]
    lines = ['  '.join(HEADER[i].ljust(widths[i]) for i in range(len(HEADER))).rstrip()]
    lines.append('  '.join('-' * widths[i] for i in range(len(HEADER))))
    for line in body:
        lines.append('  '.join(line[i].ljust(widths[i]) for i in range(len(HEADER))).rstrip())
    return lines


def render_markdown(rows):
    lines = ['| ' + ' | '.join(HEADER) + ' |',
             '|' + '|'.join(['---'] * len(HEADER)) + '|']
    for row in rows:
        lines.append('| ' + ' | '.join(cells_for(row)) + ' |')
    return lines


def sort_rows(rows):
    """Worst regression first, then the rest by size of change."""
    def key(row):
        magnitude = abs(row['deltaPct']) if row['deltaPct'] is not None else 0.0
        if row['verdict'] == VERDICT_REGRESSION:
            return (0, -magnitude, row['id'])
        if row['verdict'] == VERDICT_OK:
            return (1, -magnitude, row['id'])
        return (RANK[row['verdict']], 0.0, row['id'])
    return sorted(rows, key=key)


def parse_arguments(argv):
    parser = argparse.ArgumentParser(
        description='Compare benchmark results and gate the difference against '
                    'each metric policy.',
        epilog='Exit 0 no regression (ungateable metrics within the threshold), '
               '1 a regression or a missing metric, 2 unusable data or usage error, '
               '3 more than --max-ungateable-pct of the compared metrics ungateable.')
    parser.add_argument('--baseline', required=True, nargs='+', metavar='PATH',
                        help='baseline results: .jsonl files or directories')
    parser.add_argument('--current', required=True, nargs='+', metavar='PATH',
                        help='current results: .jsonl files or directories')
    parser.add_argument('--manifest', metavar='PATH',
                        help='bench_manifest.json: names ids outside the contract and '
                             'carries each entry\'s own noisePct, when it states one')
    parser.add_argument('--only', nargs='+', metavar='ID',
                        help='compare only these metric ids (a run narrowed by '
                             '-Group or -Suite); the rest are not compared')
    parser.add_argument('--tol-scale', type=float, default=1.0, metavar='FACTOR',
                        help='multiply every metric tolerance (default 1.0)')
    parser.add_argument('--allow-vendor-mismatch', action='store_true',
                        help='compare runs from different GPUs anyway')
    parser.add_argument('--allow-driver-mismatch', action='store_true',
                        help='compare runs from different drivers, or with a d3d9.dll '
                             'from another place, anyway')
    parser.add_argument('--allow-cpu-mismatch', action='store_true',
                        help='compare runs from different processors; CPU-bound metrics '
                             'are then not a verdict')
    parser.add_argument('--allow-build-mismatch', action='store_true',
                        help='compare a debug build against a release build anyway')
    parser.add_argument('--allow-commit-mismatch', action='store_true',
                        help='compare runs from different commits (the normal case '
                             'for a baseline; the scripted flow passes it)')
    parser.add_argument('--min-repetitions', type=int, default=1, metavar='N',
                        help='repetitions (distinct files) of a metric each side '
                             'needs (default 1)')
    parser.add_argument('--fail-on-noise', type=float, default=DEFAULT_FAIL_ON_NOISE,
                        metavar='PCT', help='default noise budget, in percent, for the '
                                            'ids whose manifest entry states no noisePct: '
                                            'how far the gated statistic may move between '
                                            'repetitions (default %g)'
                                            % DEFAULT_FAIL_ON_NOISE)
    parser.add_argument('--max-ungateable-pct', type=float,
                        default=DEFAULT_UNGATEABLE_PCT, metavar='PCT',
                        help='share of the compared metrics that may be ungateable '
                             'before the run fails on its own noise (default %g): one '
                             'flaky metric must not block a verdict, a systemic noise '
                             'problem must fail loudly' % DEFAULT_UNGATEABLE_PCT)
    parser.add_argument('--json', metavar='OUT', help='write the comparison as JSON')
    parser.add_argument('--markdown', metavar='OUT', help='write the table as Markdown')
    arguments = parser.parse_args(argv)
    if arguments.tol_scale <= 0:
        parser.error('--tol-scale must be greater than 0')
    if arguments.min_repetitions < 1:
        parser.error('--min-repetitions must be at least 1')
    if arguments.fail_on_noise < 0:
        parser.error('--fail-on-noise must not be negative')
    if not 0 <= arguments.max_ungateable_pct <= 100:
        parser.error('--max-ungateable-pct must be between 0 and 100')
    return arguments


def write_text(path, lines):
    try:
        with open(path, 'w', encoding='ascii') as handle:
            handle.write('\n'.join(lines) + '\n')
    except OSError as error:
        raise InputError('%s: cannot write: %s' % (path, error))


def write_json(path, payload):
    try:
        with open(path, 'w', encoding='ascii') as handle:
            json.dump(payload, handle, indent=2, sort_keys=False)
            handle.write('\n')
    except OSError as error:
        raise InputError('%s: cannot write: %s' % (path, error))


def new_row(impl, ident, metric, verdict, note):
    return {
        'impl': impl, 'id': ident, 'suite': metric['suite'], 'unit': metric['unit'],
        'dir': metric['dir'], 'tolPct': metric['tolPct'], 'floor': metric['floor'],
        'frames': metric['frames'],
        'baseline': metric['median'] if verdict == VERDICT_MISSING else None,
        'current': metric['median'] if verdict == VERDICT_NEW else None,
        'delta': None, 'deltaPct': None,
        'baselineLow1Pct': metric['worst1Pct'] if verdict == VERDICT_MISSING else None,
        'currentLow1Pct': metric['worst1Pct'] if verdict == VERDICT_NEW else None,
        'low1PctDeltaPct': None,
        'withinSpreadPct': metric['withinSpreadPct'],
        'betweenSpreadPct': metric['betweenSpreadPct'],
        'baselineSpreadPct': metric['withinSpreadPct'],
        'currentSpreadPct': metric['withinSpreadPct'],
        'baselineBetweenSpreadPct': metric['betweenSpreadPct'],
        'currentBetweenSpreadPct': metric['betweenSpreadPct'],
        'baselineHitchesPer1000': None, 'currentHitchesPer1000': None,
        'hitchTolerancePer1000': None,
        'hitchSamples': None,
        'noiseBudgetPct': metric['noisePct'],
        'stability': metric['stability'],
        'baselineStability': metric['stability'],
        'currentStability': metric['stability'],
        'repetitions': metric['repetitions'],
        'reasons': [], 'ungateable': [], 'gates': [], 'tradeOffs': [], 'notes': [note],
        'verdict': verdict,
    }


def main(argv):
    arguments = parse_arguments(argv)
    try:
        baseline_files = collect_paths(arguments.baseline)
        current_files = collect_paths(arguments.current)
        baseline_metrics = read_side(baseline_files)
        current_metrics = read_side(current_files)
        manifest_ids = None
        manifest_noise = {}
        manifest_tolerance = {}
        global MANIFEST_TOLERANCE
        if arguments.manifest:
            contract = read_manifest_contract(arguments.manifest)
            manifest_ids = contract['ordered']
            manifest_noise = {ident: where['noisePct']
                              for ident, where in contract['expected'].items()
                              if where['noisePct'] is not None}
            manifest_tolerance = {ident: where['tolPct']
                                  for ident, where in contract['expected'].items()
                                  if where.get('tolPct') is not None}
    except (InputError, CoverageInputError) as error:
        sys.stderr.write('bench_compare: %s\n' % error)
        return 2

    MANIFEST_TOLERANCE = manifest_tolerance

    def noise_budget(ident):
        """The entry's own budget from the manifest, else the tool's default."""
        return manifest_noise.get(ident, arguments.fail_on_noise)

    impls = sorted({impl for (impl, _) in baseline_metrics} |
                   {impl for (impl, _) in current_metrics})
    if not impls:
        sys.stderr.write('bench_compare: no metric lines in the given files\n')
        return 2

    side_reasons = {
        'baseline': side_problems(baseline_metrics, arguments),
        'current': side_problems(current_metrics, arguments),
    }
    allowed = set(arguments.only) if arguments.only else None

    rows = []
    notes = []
    excluded = set()
    for impl in impls:
        baseline_ids = {ident for (side, ident) in baseline_metrics if side == impl}
        current_ids = {ident for (side, ident) in current_metrics if side == impl}
        for ident in sorted(baseline_ids & current_ids):
            if allowed is not None and ident not in allowed:
                excluded.add(ident)
                continue
            budget = noise_budget(ident)
            rows.append(compare_metric(
                impl, ident,
                combine(baseline_metrics[(impl, ident)], budget),
                combine(current_metrics[(impl, ident)], budget),
                arguments,
                {'baseline': side_reasons['baseline'].get(impl, []),
                 'current': side_reasons['current'].get(impl, [])}))
        for ident in sorted(current_ids - baseline_ids):
            if allowed is not None and ident not in allowed:
                excluded.add(ident)
                continue
            rows.append(new_row(impl, ident,
                                combine(current_metrics[(impl, ident)],
                                        noise_budget(ident)),
                                VERDICT_NEW,
                                'no baseline: nothing to compare this id against'))
        for ident in sorted(baseline_ids - current_ids):
            if allowed is not None and ident not in allowed:
                excluded.add(ident)
                continue
            rows.append(new_row(impl, ident,
                                combine(baseline_metrics[(impl, ident)],
                                        noise_budget(ident)),
                                VERDICT_MISSING,
                                'the current run did not record this metric: either a '
                                'coverage gap or a dead benchmark'))

    if manifest_ids is not None:
        registered = set(manifest_ids)
        for row in rows:
            if row['id'] not in registered:
                row['notes'].append('not in the coverage manifest')
    for row in rows:
        for note in row['notes']:
            notes.append('%s %s: %s' % (row['impl'], row['id'], note))

    rows = sort_rows(rows)
    counts = {verdict: 0 for verdict in RANK}
    for row in rows:
        counts[row['verdict']] += 1
    regressions = counts[VERDICT_REGRESSION]
    missing = counts[VERDICT_MISSING]
    unusable = counts[VERDICT_UNUSABLE]
    ungateable = counts[VERDICT_UNGATEABLE]

    print('baseline: %d file(s), %s' % (len(baseline_files), ', '.join(impls)))
    print('current:  %d file(s), %s' % (len(current_files), ', '.join(impls)))
    if allowed is not None:
        print('only:     %d metric id(s) named; %d id(s) on these sides not compared'
              % (len(allowed), len(excluded)))
    if any(row['frames'] for row in rows):
        # A hitch rate moves in steps of 1000/count, so its tolerance has to
        # move with the sample count; the number used is in each row's JSON.
        print('hitches:  tolerance max(1, 2000/count) per 1000 samples, count being '
              'the coarser side')
    print('')
    for line in render_table(rows):
        print(line)

    sections = []
    for note in notes:
        sections.append('note: %s' % note)
    for row in rows:
        if row['tradeOffs']:
            sections.append('trade-off: %s %s improved one gate while worsening %s: %s'
                            % (row['impl'], row['id'], ', '.join(row['gates']),
                               '; '.join(row['tradeOffs'])))
        if row['verdict'] == VERDICT_REGRESSION and row['hitchTolerancePer1000']:
            sections.append('hitch gate: %s %s compares %s against %s per 1000 over %d '
                            'samples with a tolerance of %s per 1000: a rate moves in '
                            'steps of 1000/count, so 2 samples\' worth is the smallest '
                            'difference that is not one outlier'
                            % (row['impl'], row['id'],
                               format_number(row['currentHitchesPer1000']),
                               format_number(row['baselineHitchesPer1000']),
                               row['hitchSamples'] or 0,
                               format_number(row['hitchTolerancePer1000'])))
    unusable_rows = [row for row in rows if row['verdict'] == VERDICT_UNUSABLE]
    if unusable_rows:
        # The same cause usually hits every metric of a run: one line per cause,
        # with how many metrics it condemned and one id to start from.
        causes = {}
        for row in unusable_rows:
            for reason in row['reasons']:
                causes.setdefault(reason, []).append('%s %s' % (row['impl'], row['id']))
        sections.append('unusable data (%d metric(s)): not compared, because a verdict '
                        'needs a repeatable measurement on the same hardware, driver, '
                        'build and policy' % len(unusable_rows))
        for reason in sorted(causes, key=lambda text: -len(causes[text])):
            affected = causes[reason]
            sections.append('  %s  (%d metric(s), e.g. %s)'
                            % (reason, len(affected), affected[0]))
    ungateable_rows = [row for row in rows if row['verdict'] == VERDICT_UNGATEABLE]
    compared = counts[VERDICT_OK] + regressions + ungateable
    share = (100.0 * ungateable / compared) if compared else 0.0
    too_ungateable = share > arguments.max_ungateable_pct
    if ungateable_rows:
        # Not a failure by itself: one flaky metric must not block a verdict. The
        # share is what decides, and the section names every id so the metric can
        # be redesigned or given a budget from a measurement.
        sections.append('ungateable (%d of %d compared, %s%%, threshold %s%%): the '
                        'statistic the gate reads does not repeat, so a difference in it '
                        'would not be a verdict'
                        % (ungateable, compared, format_share(share),
                           format_share(arguments.max_ungateable_pct)))
        for row in ungateable_rows:
            sections.append('  %s %s  (noise budget %s%%)'
                            % (row['impl'], row['id'], format_number(row['noiseBudgetPct'])))
            for reason in row['ungateable']:
                sections.append('    %s' % reason)
    missing_rows = [row for row in rows if row['verdict'] == VERDICT_MISSING]
    if missing_rows:
        sections.append('missing from the current run (%d): the id is in the baseline and '
                        'not in the current run, so its risk is unmeasured'
                        % len(missing_rows))
        for row in missing_rows:
            sections.append('  %s %s' % (row['impl'], row['id']))
    if sections:
        print('')
        for line in sections:
            print(line)

    print('')
    print('summary: %d row(s): %d compared, %d regression(s), %d ungateable (%s%% of '
          'compared, threshold %s%%), %d unusable, %d new, %d missing'
          % (len(rows), compared, regressions, ungateable, format_share(share),
             format_share(arguments.max_ungateable_pct), unusable,
             counts[VERDICT_NEW], missing))
    if regressions:
        print('regressions: %s' % ', '.join(
            '%s %s [%s]' % (row['impl'], row['id'], ', '.join(row['gates']))
            for row in rows if row['verdict'] == VERDICT_REGRESSION))
    failures = []
    if regressions:
        failures.append('%d regression(s)' % regressions)
    if missing:
        failures.append('%d metric(s) missing from the current run' % missing)
    if failures:
        # A regression is a verdict, so it is the outcome whatever else the run
        # holds; the other two are named beside it, never instead of it.
        print('verdict: FAIL (%s)' % '; '.join(failures))
        if unusable:
            print('  besides: %d metric(s) unusable and not compared (exit 2 on their '
                  'own)' % unusable)
        if too_ungateable:
            print('  besides: %s%% of the compared metrics are ungateable, above the %s%% '
                  'threshold' % (format_share(share),
                                 format_share(arguments.max_ungateable_pct)))
    elif unusable:
        print('verdict: UNUSABLE (%d metric(s) cannot be compared: another GPU, driver, '
              'processor, build or commit, or a changed policy, supports no verdict)'
              % unusable)
        if too_ungateable:
            print('  besides: %s%% of the compared metrics are ungateable, above the %s%% '
                  'threshold' % (format_share(share),
                                 format_share(arguments.max_ungateable_pct)))
    elif too_ungateable:
        print('verdict: UNGATEABLE (%d of %d compared metric(s) ungateable, %s%% > %s%%: a '
              'systemic noise problem, not one flaky metric)'
              % (ungateable, compared, format_share(share),
                 format_share(arguments.max_ungateable_pct)))
    elif ungateable:
        print('verdict: PASS (no regression outside the tolerances; %d of %d compared '
              'metric(s) ungateable, %s%% within the %s%% threshold)'
              % (ungateable, compared, format_share(share),
                 format_share(arguments.max_ungateable_pct)))
    else:
        print('verdict: PASS (no regression outside the tolerances)')

    worst = [row for row in rows if row['verdict'] == VERDICT_REGRESSION]
    worst += [row for row in rows if row['verdict'] == VERDICT_OK]
    worst = worst[:3]
    payload = {
        'schema': 'dxup-bench-compare/1',
        'baseline': baseline_files,
        'current': current_files,
        'only': sorted(allowed) if allowed is not None else None,
        'excludedByOnly': len(excluded),
        'toleranceScale': arguments.tol_scale,
        'failOnNoise': arguments.fail_on_noise,
        'maxUngateablePct': arguments.max_ungateable_pct,
        'ungateablePct': share,
        'minRepetitions': arguments.min_repetitions,
        'counts': counts,
        'verdict': ('fail' if failures else
                    'unusable' if unusable else
                    'ungateable' if too_ungateable else 'pass'),
        'rows': rows,
        'topWorst': [{'impl': row['impl'], 'id': row['id'], 'verdict': row['verdict'],
                      'baseline': row['baseline'], 'current': row['current'],
                      'deltaPct': row['deltaPct'], 'gates': row['gates']} for row in worst],
    }
    if arguments.markdown:
        try:
            write_text(arguments.markdown, render_markdown(rows))
        except InputError as error:
            sys.stderr.write('bench_compare: %s\n' % error)
            return 2
        print('markdown: %s' % arguments.markdown)
    if arguments.json:
        try:
            write_json(arguments.json, payload)
        except InputError as error:
            sys.stderr.write('bench_compare: %s\n' % error)
            return 2
        print('json:     %s' % arguments.json)

    # 1 a regression, 2 data that support no verdict at all, 3 a run whose metrics
    # are too noisy to gate as a set. That order is the order of what a reader has
    # to act on: a regression, then a broken recording, then a broken measurement.
    if failures:
        return 1
    if unusable:
        return 2
    if too_ungateable:
        return 3
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
