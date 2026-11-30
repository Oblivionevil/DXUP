"""Compares two benchmark result sets and decides whether a difference is real.

  python bench_compare.py --baseline PATH [PATH ...] --current PATH [PATH ...]
                          [--manifest PATH] [--tol-scale 1.0]
                          [--allow-vendor-mismatch] [--allow-driver-mismatch]
                          [--min-repetitions 1] [--fail-on-noise 10]
                          [--json OUT] [--markdown OUT]

A PATH is a .jsonl results file or a directory searched recursively for *.jsonl.
Results are grouped by implementation (native or dxup) and, inside a group, by
metric id; several appearances of one id (repetitions) are combined before the
comparison, so a single lucky run cannot decide a verdict.

Every comparison uses the metric's own policy from the results file: the
direction that counts as better, the tolerance, the absolute floor, and - for
frame-time series - the 1% low and hitch gates. A frame metric may never trade a
better median for more stutter: either gate tripping is a regression, and the
verdict names the gate.

Data that cannot support a verdict is not compared: a zero, a spread above the
noise budget, too few repetitions, another GPU or another driver. Those exit 2
with the reason instead of printing "no regression".

Exit codes: 0 no regressions, 1 at least one regression (or a metric missing
from the current run), 2 unusable data or a usage error.
"""
import argparse
import json
import os
import statistics
import sys

RESULTS_SCHEMA = 'dxup-bench/1'
MANIFEST_SCHEMA = 'dxup-bench-manifest/1'
DEFAULT_FAIL_ON_NOISE = 10.0
HITCH_TOLERANCE_PER_1000 = 1.0
VERDICT_REGRESSION = 'REGRESSION'
VERDICT_OK = 'ok'
VERDICT_UNUSABLE = 'unusable'
VERDICT_NEW = 'new'
VERDICT_MISSING = 'missing'
RANK = {VERDICT_REGRESSION: 0, VERDICT_OK: 1, VERDICT_NEW: 2, VERDICT_MISSING: 3,
        VERDICT_UNUSABLE: 4}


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
            # line that opened the file, which is what the mismatch gates read.
            for field in ('vendor', 'vendorId', 'deviceId', 'driver', 'commit', 'build'):
                appearance[field] = run.get(field)
            metrics.setdefault((impl, ident), []).append(appearance)
    return metrics


def driver_version(driver):
    """The version part of a driver string.

    The Direct3D 9 runner appends which d3d9.dll answered to the adapter's
    driver string, and that path differs between two artifact directories; it
    describes the run, not the driver, so it must not trip a mismatch.
    """
    return (driver or '').split(' [')[0].strip()


def combine(appearances):
    """One metric from its repetitions: median of medians, worst spread, hitches summed."""
    medians = [float(a.get('median') or 0.0) for a in appearances]
    spreads = [float(a.get('spreadPct') or 0.0) for a in appearances]
    low1 = [float(a.get('worst1Pct') or 0.0) for a in appearances]
    hitches = sum(int(a.get('hitches') or 0) for a in appearances)
    counts = sum(int(a.get('count') or 0) for a in appearances)
    first = appearances[0]
    return {
        'id': first['id'],
        'suite': first.get('suite', ''),
        'unit': first.get('unit', ''),
        'dir': first.get('dir', 'lower'),
        'tolPct': float(first.get('tolPct') or 0.0),
        'floor': float(first.get('floor') or 0.0),
        'frames': bool(first.get('frames')),
        'median': statistics.median(medians),
        'worst1Pct': statistics.median(low1),
        # Hitches combined as a rate over every sample taken: summing counts
        # would scale with repetitions instead of describing the run.
        'hitchesPer1000': (1000.0 * hitches / counts) if counts else
                          statistics.median([float(a.get('hitchesPer1000') or 0.0)
                                             for a in appearances]),
        'hitches': hitches,
        'spreadPct': max(spreads),
        'repetitions': len(appearances),
        'files': [a['file'] for a in appearances],
        'vendor': first.get('vendor') or 'unknown',
        'vendorId': first.get('vendorId'),
        'deviceId': first.get('deviceId'),
        'driver': first.get('driver') or 'unknown',
        'commit': first.get('commit') or 'unknown',
        'build': first.get('build') or 'unknown',
    }


def hardware_of(metric):
    return (metric['vendor'], metric['vendorId'], metric['deviceId'])


def policy_differs(baseline, current):
    return (baseline['dir'] != current['dir']
            or baseline['tolPct'] != current['tolPct']
            or baseline['floor'] != current['floor']
            or baseline['frames'] != current['frames'])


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


def compare_metric(impl, ident, baseline, current, arguments):
    """The row for one metric present on both sides, with its verdict."""
    row = {
        'impl': impl, 'id': ident, 'suite': current['suite'], 'unit': current['unit'],
        'dir': current['dir'], 'tolPct': current['tolPct'], 'floor': current['floor'],
        'frames': current['frames'],
        'baseline': baseline['median'], 'current': current['median'],
        'delta': current['median'] - baseline['median'],
        'deltaPct': delta_pct(baseline['median'], current['median']),
        'baselineLow1Pct': baseline['worst1Pct'], 'currentLow1Pct': current['worst1Pct'],
        'low1PctDeltaPct': delta_pct(baseline['worst1Pct'], current['worst1Pct']),
        'baselineHitchesPer1000': baseline['hitchesPer1000'],
        'currentHitchesPer1000': current['hitchesPer1000'],
        'repetitions': min(baseline['repetitions'], current['repetitions']),
        'reasons': [], 'gates': [], 'tradeOffs': [], 'verdict': VERDICT_OK,
    }
    tolerance = current['tolPct'] * arguments.tol_scale / 100.0
    higher_is_better = current['dir'] == 'higher'

    # Unusable data first: a verdict from another GPU, another driver or a
    # noisy run would be a claim the numbers cannot support.
    if baseline['median'] == 0.0 or current['median'] == 0.0:
        side = 'baseline' if baseline['median'] == 0.0 else 'current'
        row['reasons'].append('%s median is 0: the metric measured nothing' % side)
    if current['frames'] and (baseline['worst1Pct'] == 0.0 or current['worst1Pct'] == 0.0):
        # A frame series whose slowest samples are 0 also means the timer
        # answered nothing; a 0 there would read as a 1% low win.
        side = 'baseline' if baseline['worst1Pct'] == 0.0 else 'current'
        row['reasons'].append('%s 1%% low is 0: the frame timer answered nothing' % side)
    if baseline['spreadPct'] > arguments.fail_on_noise:
        row['reasons'].append('baseline spread %s%% > noise budget %s%%'
                              % (format_number(baseline['spreadPct']),
                                 format_number(arguments.fail_on_noise)))
    if current['spreadPct'] > arguments.fail_on_noise:
        row['reasons'].append('current spread %s%% > noise budget %s%%'
                              % (format_number(current['spreadPct']),
                                 format_number(arguments.fail_on_noise)))
    if baseline['repetitions'] < arguments.min_repetitions:
        row['reasons'].append('baseline has %d repetition(s) < %d required'
                              % (baseline['repetitions'], arguments.min_repetitions))
    if current['repetitions'] < arguments.min_repetitions:
        row['reasons'].append('current has %d repetition(s) < %d required'
                              % (current['repetitions'], arguments.min_repetitions))
    if hardware_of(baseline) != hardware_of(current) and not arguments.allow_vendor_mismatch:
        row['reasons'].append('vendor mismatch: baseline %s, current %s'
                              % (describe_hardware(baseline), describe_hardware(current)))
    if (driver_version(baseline['driver']) != driver_version(current['driver'])
            and not arguments.allow_driver_mismatch):
        row['reasons'].append('driver mismatch: baseline %s, current %s'
                              % (baseline['driver'], current['driver']))
    if policy_differs(baseline, current):
        # The policy lives in the code under test: the current side decides how
        # this comparison is judged, and the change is named so it is not hidden.
        row['notes'] = ['policy changed since the baseline (tol %s%% -> %s%%, floor %s -> %s)'
                        % (format_number(baseline['tolPct']), format_number(current['tolPct']),
                           format_number(baseline['floor']), format_number(current['floor']))]
    if row['reasons']:
        row['verdict'] = VERDICT_UNUSABLE
        return row

    gates = [('median', baseline['median'], current['median'])]
    if current['frames']:
        # No change may improve one and worsen another silently.
        gates.append(('1% low', baseline['worst1Pct'], current['worst1Pct']))
    regressed = []
    improved = []
    for gate, base_value, cur_value in gates:
        gate_worse, gate_better = gate_regression(base_value, cur_value, tolerance,
                                                  current['floor'], higher_is_better)
        if gate_worse:
            regressed.append(gate)
        if gate_better:
            improved.append(gate)
    if current['frames']:
        change = current['hitchesPer1000'] - baseline['hitchesPer1000']
        if change > HITCH_TOLERANCE_PER_1000:
            regressed.append('hitches')
        elif change < -HITCH_TOLERANCE_PER_1000:
            improved.append('hitches')
    row['gates'] = regressed
    if regressed:
        row['verdict'] = VERDICT_REGRESSION
        if improved:
            row['tradeOffs'].append('improved %s while worsening %s'
                                    % (', '.join(improved), ', '.join(regressed)))
    return row


def describe_hardware(metric):
    return '%s %s:%s' % (metric['vendor'], hex_id(metric['vendorId']), hex_id(metric['deviceId']))


def hex_id(value):
    return '0x%04X' % value if isinstance(value, int) else 'unknown'


def format_number(value):
    if value is None:
        return '-'
    if isinstance(value, float):
        return '%.6g' % value
    return str(value)


def format_delta(value):
    if value is None:
        return '-'
    return '%+.6g' % value


def format_percent(value):
    if value is None:
        return '-'
    return '%+.2f' % value


def render_table(rows):
    header = ('impl', 'id', 'baseline', 'current', 'delta', 'delta %', '1% low %', 'verdict')
    body = []
    for row in rows:
        verdict = row['verdict']
        if row['verdict'] == VERDICT_REGRESSION:
            verdict = 'REGRESSION [%s]' % ', '.join(row['gates'])
        body.append((row['impl'], row['id'], format_number(row['baseline']),
                     format_number(row['current']), format_delta(row['delta']),
                     format_percent(row['deltaPct']),
                     format_percent(row['low1PctDeltaPct']) if row['frames'] else '-',
                     verdict))
    widths = [max(len(header[i]), *(len(line[i]) for line in body)) if body else len(header[i])
              for i in range(len(header))]
    lines = ['  '.join(header[i].ljust(widths[i]) for i in range(len(header))).rstrip()]
    lines.append('  '.join('-' * widths[i] for i in range(len(header))))
    for line in body:
        lines.append('  '.join(line[i].ljust(widths[i]) for i in range(len(header))).rstrip())
    return lines


def render_markdown(rows):
    header = ('impl', 'id', 'baseline', 'current', 'delta', 'delta %', '1% low %', 'verdict')
    lines = ['| ' + ' | '.join(header) + ' |',
             '|' + '|'.join(['---'] * len(header)) + '|']
    for row in rows:
        verdict = row['verdict']
        if row['verdict'] == VERDICT_REGRESSION:
            verdict = 'REGRESSION [%s]' % ', '.join(row['gates'])
        cells = [row['impl'], row['id'], format_number(row['baseline']),
                 format_number(row['current']), format_delta(row['delta']),
                 format_percent(row['deltaPct']),
                 format_percent(row['low1PctDeltaPct']) if row['frames'] else '-', verdict]
        lines.append('| ' + ' | '.join(cells) + ' |')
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
        epilog='Exit 0 no regressions, 1 a regression or a missing metric, '
               '2 unusable data or usage error.')
    parser.add_argument('--baseline', required=True, nargs='+', metavar='PATH',
                        help='baseline results: .jsonl files or directories')
    parser.add_argument('--current', required=True, nargs='+', metavar='PATH',
                        help='current results: .jsonl files or directories')
    parser.add_argument('--manifest', metavar='PATH',
                        help='bench_manifest.json, to name ids outside the contract')
    parser.add_argument('--tol-scale', type=float, default=1.0, metavar='FACTOR',
                        help='multiply every metric tolerance (default 1.0)')
    parser.add_argument('--allow-vendor-mismatch', action='store_true',
                        help='compare runs from different GPUs anyway')
    parser.add_argument('--allow-driver-mismatch', action='store_true',
                        help='compare runs from different drivers anyway')
    parser.add_argument('--min-repetitions', type=int, default=1, metavar='N',
                        help='appearances of a metric each side needs (default 1)')
    parser.add_argument('--fail-on-noise', type=float, default=DEFAULT_FAIL_ON_NOISE,
                        metavar='PCT', help='spreadPct above which a run is noise '
                                            '(default %g)' % DEFAULT_FAIL_ON_NOISE)
    parser.add_argument('--json', metavar='OUT', help='write the comparison as JSON')
    parser.add_argument('--markdown', metavar='OUT', help='write the table as Markdown')
    arguments = parser.parse_args(argv)
    if arguments.tol_scale <= 0:
        parser.error('--tol-scale must be greater than 0')
    if arguments.min_repetitions < 1:
        parser.error('--min-repetitions must be at least 1')
    if arguments.fail_on_noise < 0:
        parser.error('--fail-on-noise must not be negative')
    return arguments


def read_manifest_ids(path):
    try:
        with open(path, 'r', encoding='utf-8') as handle:
            manifest = json.load(handle)
    except OSError as error:
        raise InputError('%s: cannot read: %s' % (path, error))
    except ValueError as error:
        raise InputError('%s: not JSON: %s' % (path, error))
    if not isinstance(manifest, dict) or manifest.get('schema') != MANIFEST_SCHEMA:
        raise InputError('%s: schema %r is not %s'
                         % (path, manifest.get('schema') if isinstance(manifest, dict) else None,
                            MANIFEST_SCHEMA))
    ids = []
    for group in manifest.get('groups') or []:
        for area in group.get('areas') or []:
            ids.extend(area.get('metrics') or [])
    return ids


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


def main(argv):
    arguments = parse_arguments(argv)
    try:
        baseline_files = collect_paths(arguments.baseline)
        current_files = collect_paths(arguments.current)
        baseline_metrics = read_side(baseline_files)
        current_metrics = read_side(current_files)
        manifest_ids = read_manifest_ids(arguments.manifest) if arguments.manifest else None
    except InputError as error:
        sys.stderr.write('bench_compare: %s\n' % error)
        return 2

    impls = sorted({impl for (impl, _) in baseline_metrics} |
                   {impl for (impl, _) in current_metrics})
    if not impls:
        sys.stderr.write('bench_compare: no metric lines in the given files\n')
        return 2

    rows = []
    notes = []
    for impl in impls:
        baseline_ids = {ident for (side, ident) in baseline_metrics if side == impl}
        current_ids = {ident for (side, ident) in current_metrics if side == impl}
        for ident in sorted(baseline_ids & current_ids):
            baseline = combine(baseline_metrics[(impl, ident)])
            current = combine(current_metrics[(impl, ident)])
            rows.append(compare_metric(impl, ident, baseline, current, arguments))
        for ident in sorted(current_ids - baseline_ids):
            current = combine(current_metrics[(impl, ident)])
            rows.append({'impl': impl, 'id': ident, 'suite': current['suite'],
                         'unit': current['unit'], 'dir': current['dir'],
                         'tolPct': current['tolPct'], 'floor': current['floor'],
                         'frames': current['frames'], 'baseline': None,
                         'current': current['median'], 'delta': None, 'deltaPct': None,
                         'baselineLow1Pct': None, 'currentLow1Pct': current['worst1Pct'],
                         'low1PctDeltaPct': None,
                         'repetitions': current['repetitions'],
                         'reasons': [], 'gates': [], 'tradeOffs': [],
                         'notes': ['no baseline: nothing to compare this id against'],
                         'verdict': VERDICT_NEW})
        for ident in sorted(baseline_ids - current_ids):
            baseline = combine(baseline_metrics[(impl, ident)])
            rows.append({'impl': impl, 'id': ident, 'suite': baseline['suite'],
                         'unit': baseline['unit'], 'dir': baseline['dir'],
                         'tolPct': baseline['tolPct'], 'floor': baseline['floor'],
                         'frames': baseline['frames'], 'baseline': baseline['median'],
                         'current': None, 'delta': None, 'deltaPct': None,
                         'baselineLow1Pct': baseline['worst1Pct'], 'currentLow1Pct': None,
                         'low1PctDeltaPct': None,
                         'repetitions': baseline['repetitions'],
                         'reasons': ['the current run did not record this metric: '
                                     'either a coverage gap or a dead benchmark'],
                         'gates': [], 'tradeOffs': [], 'verdict': VERDICT_MISSING})

    if manifest_ids is not None:
        registered = set(manifest_ids)
        for row in rows:
            if row['id'] not in registered:
                row.setdefault('notes', []).append('not in the coverage manifest')
    for row in rows:
        for note in row.get('notes') or []:
            notes.append('%s %s: %s' % (row['impl'], row['id'], note))

    rows = sort_rows(rows)
    counts = {verdict: 0 for verdict in RANK}
    for row in rows:
        counts[row['verdict']] += 1
    regressions = counts[VERDICT_REGRESSION]
    missing = counts[VERDICT_MISSING]
    unusable = counts[VERDICT_UNUSABLE]

    print('baseline: %d file(s), %s' % (len(baseline_files), ', '.join(impls)))
    print('current:  %d file(s), %s' % (len(current_files), ', '.join(impls)))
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
    unusable_rows = [row for row in rows if row['verdict'] == VERDICT_UNUSABLE]
    if unusable_rows:
        # The same cause usually hits every metric of a run: one line per cause,
        # with how many metrics it condemned and one id to start from.
        causes = {}
        for row in unusable_rows:
            for reason in row['reasons']:
                causes.setdefault(reason, []).append('%s %s' % (row['impl'], row['id']))
        sections.append('unusable data (%d metric(s)): not compared, because a verdict '
                        'needs a repeatable measurement on the same hardware'
                        % len(unusable_rows))
        for reason in sorted(causes, key=lambda text: -len(causes[text])):
            affected = causes[reason]
            sections.append('  %s  (%d metric(s), e.g. %s)'
                            % (reason, len(affected), affected[0]))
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
    print('summary: %d compared, %d regression(s), %d unusable, %d new, %d missing'
          % (counts[VERDICT_OK] + regressions, regressions, unusable,
             counts[VERDICT_NEW], missing))
    if regressions:
        print('regressions: %s' % ', '.join(
            '%s %s [%s]' % (row['impl'], row['id'], ', '.join(row['gates']))
            for row in rows if row['verdict'] == VERDICT_REGRESSION))
    failures = []
    if unusable:
        # Both are reported: unusable data must not hide a regression either.
        failures.append('%d metric(s) unusable' % unusable)
    if regressions:
        failures.append('%d regression(s)' % regressions)
    if missing:
        failures.append('%d metric(s) missing from the current run' % missing)
    if failures:
        print('verdict: FAIL (%s)' % '; '.join(failures))
    else:
        print('verdict: PASS (no regression outside the tolerances)')

    worst = [row for row in rows if row['verdict'] == VERDICT_REGRESSION]
    worst += [row for row in rows if row['verdict'] == VERDICT_OK]
    worst = worst[:3]
    payload = {
        'schema': 'dxup-bench-compare/1',
        'baseline': baseline_files,
        'current': current_files,
        'toleranceScale': arguments.tol_scale,
        'failOnNoise': arguments.fail_on_noise,
        'minRepetitions': arguments.min_repetitions,
        'counts': counts,
        'verdict': 'fail' if (regressions or missing or unusable) else 'pass',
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

    if unusable:
        return 2
    if regressions or missing:
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
