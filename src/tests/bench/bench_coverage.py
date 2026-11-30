"""Checks benchmark results against the coverage contract in bench_manifest.json.

  python bench_coverage.py --manifest PATH --results FILE [FILE ...]
                           [--require-platform native] [--require-platform dxup]
                           [--min-samples 5] [--max-spread 10] [--strict] [--json OUT]

The manifest names every risk a performance change can introduce and the metric
ids that prove the risk was measured. A run missing an id is reported under its
area, with the reason, so a benchmark that stopped running cannot pass as "no
regression": silence is the failure this tool exists to catch.

A metric recorded with a gated statistic that does not repeat is reported as
ungateable, under its own heading: coverage does not fail for it, because
whether the run can be judged is the comparison's question and its own share
threshold decides (bench_compare.py --max-ungateable-pct). A manifest entry may
state a noisePct of its own; entries that do not are held to --max-spread.

The noise vocabulary lives here - the default budget, the statistic each kind of
metric gates, the hitch rate's quantisation - and bench_compare.py imports it,
so the two tools can never disagree about what "repeatable" means.

Exit codes: 0 every required platform measured every metric, 1 coverage is
incomplete (or a --strict finding failed), 2 usage error or unreadable input.
"""
import argparse
import json
import math
import os
import statistics
import sys

RESULTS_SCHEMA = 'dxup-bench/1'
MANIFEST_SCHEMA = 'dxup-bench-manifest/1'
DEFAULT_MIN_SAMPLES = 5
# The noise budget, defined once: bench_compare.py imports this number, so a
# metric can never pass coverage here and be refused as noise there.
DEFAULT_NOISE_PCT = 10.0
DEFAULT_MAX_SPREAD = DEFAULT_NOISE_PCT


class InputError(Exception):
    """A file that cannot be read as benchmark results or as a manifest."""


def read_json_lines(path):
    """Every non-empty line of `path`, as a JSON object, with its line number."""
    if os.path.isdir(path):
        raise InputError('%s: is a directory; name each results file, or let '
                         'bench_compare.py take the directory' % path)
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


def read_results(paths):
    """Metric appearances keyed by (impl, id); unknown kinds are skipped."""
    metrics = {}
    skips = {}
    impls = []
    for path in paths:
        run = None
        for source, number, record in read_json_lines(path):
            schema = record.get('schema')
            if schema == MANIFEST_SCHEMA:
                # A manifest line carries no measurement; it is valid, not a metric.
                continue
            if schema != RESULTS_SCHEMA:
                raise InputError('%s:%d: schema %r is neither %s nor %s'
                                 % (source, number, schema, RESULTS_SCHEMA, MANIFEST_SCHEMA))
            kind = record.get('kind')
            if kind == 'run':
                run = record
                impl = record.get('impl')
                if not impl or impl == 'unknown':
                    # DXUP_BENCH_IMPL unset: numbers that belong to nobody cannot
                    # satisfy a platform requirement.
                    impls.append('unknown')
                else:
                    impls.append(impl)
                continue
            if kind != 'metric':
                # A skip note is the suite saying why an id has no number here.
                # It is not coverage, but it is the difference between a gap
                # and an id this session cannot measure at all.
                if kind == 'note':
                    key = record.get('key') or ''
                    impl = run.get('impl') if run else None
                    if key.startswith('skip.') and impl:
                        skips[(impl, key[5:])] = record.get('value') or ''
                continue
            impl = run.get('impl') if run else None
            if not impl or impl == 'unknown':
                raise InputError('%s:%d: metric %r has no run line with an impl; '
                                 'it cannot be attributed to native or dxup'
                                 % (source, number, record.get('id')))
            ident = record.get('id')
            if not ident:
                raise InputError('%s:%d: metric line without an id' % (source, number))
            appearance = dict(record)
            appearance['file'] = source
            appearance['line'] = number
            metrics.setdefault((impl, ident), []).append(appearance)
    return metrics, impls, skips


def read_manifest(path):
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

    groups = []
    expected = {}
    for group in manifest.get('groups') or []:
        group_id = group.get('group')
        areas = []
        for area in group.get('areas') or []:
            area_id = area.get('id')
            # An entry may state how variable its own measurement legitimately
            # is; one that does not is held to the default budget. The number
            # belongs to the measurement, so it is set from a re-measurement,
            # never to make a run pass.
            noise_pct = area.get('noisePct')
            if noise_pct is not None:
                if isinstance(noise_pct, bool) or not isinstance(noise_pct, (int, float)) or \
                        not math.isfinite(float(noise_pct)) or float(noise_pct) <= 0:
                    raise InputError('%s: area %s: noisePct %r is not a positive number'
                                     % (path, area_id, noise_pct))
                noise_pct = float(noise_pct)
            # Optional calibrated tolerance: the share a metric may move between
            # two runs of one build before a difference is called a change. It is
            # measured, recorded beside the metric, and re-derived when the
            # machine or the workload changes.
            tol_pct = area.get('tolPct')
            if tol_pct is not None:
                if isinstance(tol_pct, bool) or not isinstance(tol_pct, (int, float)) or not math.isfinite(float(tol_pct)) or float(tol_pct) <= 0:
                    raise InputError('%s: area %s: tolPct %r is not a positive number'
                                     % (path, area_id, tol_pct))
                tol_pct = float(tol_pct)
            ids = []
            for ident in area.get('metrics') or []:
                if ident in expected:
                    raise InputError('%s: metric id %s appears in areas %s and %s'
                                     % (path, ident, expected[ident]['area'], area_id))
                expected[ident] = {'group': group_id, 'area': area_id,
                                   'why': area.get('why', ''),
                                   'requires': area.get('requires') or [],
                                   'executable': group.get('executable', ''),
                                   'noisePct': noise_pct,
                                   'tolPct': tol_pct}
                ids.append(ident)
            areas.append({'id': area_id, 'why': area.get('why', ''), 'metrics': ids})
        groups.append({'group': group_id, 'areas': areas,
                       'executable': group.get('executable', '')})
    if not expected:
        raise InputError('%s: names no metric ids; there is nothing to require' % path)
    return {'path': path, 'platforms': manifest.get('platforms') or [],
            'groups': groups, 'expected': expected, 'ordered': list(expected)}


def group_rows(groups, present):
    rows = []
    for group in groups:
        areas_all = 0
        areas_covered = 0
        metrics_all = 0
        metrics_covered = 0
        for area in group['areas']:
            metrics_all += len(area['metrics'])
            present_ids = [m for m in area['metrics'] if m in present]
            metrics_covered += len(present_ids)
            areas_all += 1
            # An area is covered only when every id it names was measured: one
            # missing id leaves its risk unmeasured whatever the others show.
            if len(present_ids) == len(area['metrics']):
                areas_covered += 1
        rows.append({'group': group['group'], 'areasCovered': areas_covered,
                     'areasRequired': areas_all, 'metricsCovered': metrics_covered,
                     'metricsRequired': metrics_all})
    return rows


def metric_findings(appearances, min_samples):
    """The warnings one measured metric earned, and the file they came from.

    These are faults of the data itself - too few samples, a line that does not
    say what it summarises, a metric that measured nothing - and they are what
    --strict fails on. How repeatable the gated statistic is, is not one of
    them: see stability_judgements().
    """
    findings = []
    worst_count = None
    worst_count_file = None
    zero_file = None
    missing_median_file = None
    bad_spread_file = None
    missing_count_file = None
    for appearance in appearances:
        count = appearance.get('count')
        if isinstance(count, bool) or not isinstance(count, (int, float)):
            if missing_count_file is None:
                missing_count_file = appearance['file']
        elif worst_count is None or count < worst_count:
            worst_count = count
            worst_count_file = appearance['file']
        spread = appearance.get('spreadPct')
        if isinstance(spread, bool) or not isinstance(spread, (int, float)) or \
                not math.isfinite(float(spread)):
            if bad_spread_file is None:
                bad_spread_file = appearance['file']
        median = appearance.get('median')
        if isinstance(median, bool) or not isinstance(median, (int, float)) or \
                not math.isfinite(float(median)):
            # A line without a usable median measured nothing, and a comparison
            # can never gate it: that is a coverage gap, not a thin sample.
            if missing_median_file is None:
                missing_median_file = appearance['file']
        elif median == 0 and zero_file is None:
            zero_file = appearance['file']
    if worst_count is not None and worst_count < min_samples:
        findings.append('%d sample(s) < %d required' % (worst_count, min_samples))
    if missing_count_file is not None:
        findings.append('count missing: the metric line does not say how many samples '
                        'it summarises')
    if bad_spread_file is not None:
        findings.append('spreadPct missing or not a finite number: the metric measured '
                        'nothing usable')
    if missing_median_file is not None:
        findings.append('median missing or not a finite number: the metric measured '
                        'nothing a comparison could gate')
    if zero_file is not None:
        findings.append('median 0: the metric measured nothing')
    files = [worst_count_file, missing_count_file, bad_spread_file,
             missing_median_file, zero_file]
    files = [name for name in files if name]
    return findings, (files[0] if files else None)


def format_number(value):
    return ('%.6g' % value) if isinstance(value, float) else str(value)


# -- the noise vocabulary, shared with bench_compare.py ----------------------
#
# A metric is gateable when the statistic a comparison reads from it repeats,
# not when its distribution is narrow. spreadPct is the standard deviation of
# the sample set over its mean, which a bimodal frame series - exactly what a
# hitch suite measures - makes huge by construction while every frame of it
# repeats. What a comparison gates, and so what has to be stable, is:
#   * the median, for a throughput or per-call metric (frames: false);
#   * the 1% low and the hitch rate, for a frame series (frames: true).
# Those, and only those, are judged.
#
# A hitch rate moves in steps of 1000 / count, so a flat 1.0 per 1000 turns one
# ordinary outlier in a 7-sample run (142.9 per 1000) into a real difference.
# Two samples' worth, never below the flat 1.0, is the smallest difference that
# is not one outlier.
HITCH_TOLERANCE_PER_1000 = 1.0

STATISTIC_NAMES = {'median': 'median', 'worst1Pct': '1% low',
                   'hitchesPer1000': 'hitches'}


def hitch_tolerance(samples):
    """Per-1000 tolerance for a hitch count over `samples` samples."""
    if not samples or samples <= 0:
        return HITCH_TOLERANCE_PER_1000
    return max(HITCH_TOLERANCE_PER_1000, 2.0 * 1000.0 / samples)


def gated_statistics(frames):
    """The statistics of one metric a comparison gates, and so must repeat."""
    return ('worst1Pct', 'hitchesPer1000') if frames else ('median',)


def statistic_name(statistic):
    return STATISTIC_NAMES.get(statistic, statistic)


def format_reading(value):
    """A deviation as a person reads it: two decimals, three digits above 100."""
    if value is None:
        return '-'
    if abs(value) >= 100.0:
        return '%.3g' % value
    return '%.2f' % value


def format_deviation(value, unit):
    if unit == 'per1000':
        return '%s per 1000' % format_reading(value)
    return '%s%%' % format_reading(value)


def per_repetition_values(appearances):
    """Each repetition's own value for every statistic: {file: {statistic: value}}.

    Two metric lines for one id in one file are one repetition - two
    executables append to the same results file - so the median of them is that
    repetition's value, which is also how bench_compare.py combines them.
    """
    grouped = {}
    for appearance in appearances:
        grouped.setdefault(appearance.get('file') or '?', []).append(appearance)
    values = {}
    for name, group in grouped.items():
        entry = {}
        for field in ('median', 'worst1Pct'):
            numbers = [float(appearance[field]) for appearance in group
                       if isinstance(appearance.get(field), (int, float))
                       and not isinstance(appearance.get(field), bool)
                       and math.isfinite(float(appearance[field]))]
            if numbers:
                entry[field] = statistics.median(numbers)
        rates = []
        counts = []
        for appearance in group:
            hitches = appearance.get('hitches')
            count = appearance.get('count')
            if isinstance(hitches, (int, float)) and not isinstance(hitches, bool) \
                    and isinstance(count, (int, float)) \
                    and not isinstance(count, bool) and count > 0:
                rates.append(1000.0 * float(hitches) / float(count))
                counts.append(int(count))
        if rates:
            entry['hitchesPer1000'] = statistics.median(rates)
            entry['hitchSamples'] = min(counts)
        values[name] = entry
    return values


def stability_judgements(appearances, frames, noise_pct, unit=''):
    """How repeatable the gated statistics of one metric on one side are.

    One dict per gated statistic: its name, where the judgement came from, the
    deviation it measured, the budget it is held to, and whether it passed.
    `measured` false means the data cannot answer the question at all, which
    makes the metric ungateable - never unusable, and never a clamp to a number
    that hides the answer.

    With two or more repetitions the judgement is the agreement of the
    statistic between them, measured from their median: that is what decides
    whether a difference of that statistic is a verdict, and a single lucky run
    cannot tighten or loosen it. With one repetition only the median has a
    within-run spread to fall back on; nothing recorded says how stable a 1%
    low or a hitch rate is, so a single run cannot judge them.
    """
    values = per_repetition_values(appearances)
    judgements = []
    for statistic in gated_statistics(frames):
        name = statistic_name(statistic)
        numbers = [entry[statistic] for entry in values.values()
                   if statistic in entry]
        if len(numbers) >= 2:
            reference = statistics.median(numbers)
            deviation = max(abs(value - reference) for value in numbers)
            if statistic == 'hitchesPer1000':
                samples = [entry['hitchSamples'] for entry in values.values()
                           if entry.get('hitchSamples')]
                budget = hitch_tolerance(min(samples) if samples else 0)
                judgements.append({
                    'statistic': statistic, 'name': name, 'measured': True,
                    'source': 'between repetitions',
                    'deviation': deviation, 'budget': budget, 'unit': 'per1000',
                    'stable': deviation <= budget,
                    'text': '%s differs by %s between repetitions (median %s per 1000), '
                            'budget %s'
                            % (name, format_deviation(deviation, 'per1000'),
                               format_reading(reference),
                               format_deviation(budget, 'per1000')),
                })
            elif reference > 0:
                deviation = deviation * 100.0 / reference
                judgements.append({
                    'statistic': statistic, 'name': name, 'measured': True,
                    'source': 'between repetitions',
                    'deviation': deviation, 'budget': noise_pct, 'unit': 'pct',
                    'stable': deviation <= noise_pct,
                    'text': '%s differs by %s between repetitions (median %s %s), '
                            'budget %s%%'
                            % (name, format_deviation(deviation, 'pct'),
                               format_reading(reference), unit,
                               format_reading(noise_pct)),
                })
            else:
                judgements.append({
                    'statistic': statistic, 'name': name, 'measured': False,
                    'source': 'between repetitions', 'deviation': None,
                    'budget': noise_pct, 'unit': 'pct', 'stable': False,
                    'text': '%s cannot be judged: its reference is 0, so no repetition '
                            'measured it' % name,
                })
            continue
        if statistic == 'median':
            spreads = [float(appearance['spreadPct']) for appearance in appearances
                       if isinstance(appearance.get('spreadPct'), (int, float))
                       and not isinstance(appearance.get('spreadPct'), bool)
                       and math.isfinite(float(appearance['spreadPct']))]
            if spreads:
                deviation = max(spreads)
                judgements.append({
                    'statistic': statistic, 'name': name, 'measured': True,
                    'source': 'inside one run',
                    'deviation': deviation, 'budget': noise_pct, 'unit': 'pct',
                    'stable': deviation <= noise_pct,
                    'text': 'median spread %s inside one run, budget %s%% (one '
                            'repetition: this is the only stability the run records)'
                            % (format_deviation(deviation, 'pct'),
                               format_reading(noise_pct)),
                })
            else:
                judgements.append({
                    'statistic': statistic, 'name': name, 'measured': False,
                    'source': 'inside one run', 'deviation': None,
                    'budget': noise_pct, 'unit': 'pct', 'stable': False,
                    'text': 'median cannot be judged: spreadPct is missing or not a '
                            'number, so a single run says nothing about it',
                })
            continue
        judgements.append({
            'statistic': statistic, 'name': name, 'measured': False,
            'source': 'inside one run', 'deviation': None,
            'budget': noise_pct, 'unit': 'pct', 'stable': False,
            'text': '%s cannot be judged: one repetition, and the spreadPct it records '
                    'is the width of the distribution, not the stability of the %s; a '
                    'second repetition decides it' % (name, name),
        })
    return judgements


def instability(judgements):
    """The judgements that stop a metric being gated: unmeasured first, then unstable."""
    problems = [judgement for judgement in judgements if not judgement['measured']]
    problems.extend(judgement for judgement in judgements
                    if judgement['measured'] and not judgement['stable'])
    return problems


def wrap(text, indent, continuation, width=98):
    """`text` broken to fit `width`, each line indented as asked."""
    lines = []
    current = ''
    for word in text.split():
        prefix = indent if not lines else continuation
        if current and len(prefix) + len(current) + 1 + len(word) > width:
            lines.append(prefix + current)
            current = word
        else:
            current = (current + ' ' + word) if current else word
    if current:
        lines.append((indent if not lines else continuation) + current)
    return lines


def write_json(path, payload):
    try:
        with open(path, 'w', encoding='ascii') as handle:
            json.dump(payload, handle, indent=2, sort_keys=False)
            handle.write('\n')
    except OSError as error:
        raise InputError('%s: cannot write: %s' % (path, error))


def parse_arguments(argv):
    parser = argparse.ArgumentParser(
        description='Check benchmark results against the coverage contract.',
        epilog='Exit 0 covered, 1 coverage incomplete or --strict failure, 2 usage error.')
    parser.add_argument('--manifest', required=True, help='bench_manifest.json')
    parser.add_argument('--results', required=True, nargs='+', metavar='FILE',
                        help='results JSONL files')
    parser.add_argument('--require-platform', action='append', metavar='IMPL',
                        choices=['native', 'dxup'],
                        help='platform that must have every metric (repeatable; '
                             'default: the manifest platforms)')
    parser.add_argument('--min-samples', type=int, default=DEFAULT_MIN_SAMPLES,
                        help='samples a metric needs (default %d)' % DEFAULT_MIN_SAMPLES)
    parser.add_argument('--max-spread', type=float, default=DEFAULT_MAX_SPREAD,
                        help='noise budget, in percent, for the entries that do not '
                             'state a noisePct of their own (default %g); it judges the '
                             'repeatability of the statistic the comparison gates, and '
                             'never fails coverage' % DEFAULT_MAX_SPREAD)
    parser.add_argument('--strict', action='store_true',
                        help='treat data faults (thin, missing or empty metrics) as '
                             'coverage failures; an ungateable statistic is not one')
    parser.add_argument('--json', metavar='OUT', help='write the report as JSON')
    arguments = parser.parse_args(argv)
    if not arguments.require_platform:
        # Without an explicit platform the contract is still the whole suite:
        # requiring nothing would make every run pass.
        arguments.require_platform = ['native', 'dxup']
    if arguments.min_samples < 1:
        parser.error('--min-samples must be at least 1')
    if arguments.max_spread < 0:
        parser.error('--max-spread must not be negative')
    return arguments


def main(argv):
    arguments = parse_arguments(argv)
    try:
        manifest = read_manifest(arguments.manifest)
        metrics, impls, skips = read_results(arguments.results)
    except InputError as error:
        sys.stderr.write('bench_coverage: %s\n' % error)
        return 2

    for platform in arguments.require_platform:
        if platform not in manifest['platforms']:
            sys.stderr.write('bench_coverage: %s: platform %r is not in the manifest '
                             '(it names: %s)\n'
                             % (arguments.manifest, platform, ', '.join(manifest['platforms'])))
            return 2

    expected = manifest['expected']

    report = {
        'schema': 'dxup-bench-coverage/1',
        'manifest': manifest['path'],
        'results': list(arguments.results),
        'requiredPlatforms': list(arguments.require_platform),
        'minSamples': arguments.min_samples,
        'maxSpread': arguments.max_spread,
        'strict': bool(arguments.strict),
        'platforms': {},
        'missing': [],
        'missingCounts': {},
        'relaxed': [],
        'relaxedCounts': {},
        'ungateable': [],
        'warnings': [],
        'unknownMetrics': [],
        'verdict': 'pass',
    }

    unknown_impls = 'unknown' in impls
    print('manifest: %s (%d metric ids in %d groups)'
          % (manifest['path'], len(expected), len(manifest['groups'])))
    print('results:  %d file(s)' % len(arguments.results))
    print('required: %s' % ', '.join(arguments.require_platform))
    if unknown_impls:
        # A results file without DXUP_BENCH_IMPL cannot be attributed, and an
        # unattributable run is a coverage gap, not a pass.
        print('note:     a run line has no impl (DXUP_BENCH_IMPL unset); '
              'its metrics satisfy no platform')
    print('')

    incomplete = False
    for platform in arguments.require_platform:
        present = {ident for (impl, ident) in metrics if impl == platform}
        rows = group_rows(manifest['groups'], present)
        print(platform)
        print('  %-13s %10s %12s' % ('group', 'areas', 'metrics'))
        for row in rows:
            print('  %-13s %10s %12s'
                  % (row['group'], '%d/%d' % (row['areasCovered'], row['areasRequired']),
                     '%d/%d' % (row['metricsCovered'], row['metricsRequired'])))
        print('  %-13s %10s %12s'
              % ('all', '%d/%d' % (sum(r['areasCovered'] for r in rows),
                                   sum(r['areasRequired'] for r in rows)),
                 '%d/%d' % (sum(r['metricsCovered'] for r in rows),
                            sum(r['metricsRequired'] for r in rows))))
        print('')

        missing_here = [ident for ident in manifest['ordered'] if ident not in present]
        if not present:
            print('  no results for %s: no metric line carries that impl' % platform)
            print('')
        measured = {}
        ungateable = []
        for ident in manifest['ordered']:
            appearances = metrics.get((platform, ident))
            if not appearances:
                continue
            where = expected[ident]
            budget = where['noisePct'] if where['noisePct'] is not None \
                else arguments.max_spread
            frames = bool(appearances[0].get('frames'))
            judgements = stability_judgements(
                appearances, frames, budget, appearances[0].get('unit') or '')
            problems = instability(judgements)
            measured[ident] = {
                'appearances': len(appearances),
                'count': min(appearance.get('count') or 0 for appearance in appearances),
                'spreadPct': max(appearance.get('spreadPct') or 0.0
                                 for appearance in appearances),
                'noisePct': budget,
                'stability': judgements,
                'ungateable': bool(problems),
            }
            if problems:
                ungateable.append((ident, budget, problems))
        report['platforms'][platform] = {'groups': rows, 'metrics': measured,
                                         'ungateable': [ident for ident, _, _ in ungateable]}

        if ungateable:
            # Not a coverage gap and not a failure: the id was measured, but the
            # statistic a comparison would read from it does not repeat here, so
            # a difference in it would not be a verdict. Whether that is one
            # flaky metric or a systemic noise problem is the comparison's
            # question, and its share threshold answers it.
            print('  not gateable for %s (%d): the statistic the comparison gates does '
                  'not repeat, so a difference there would not be a verdict'
                  % (platform, len(ungateable)))
            for ident, budget, problems in ungateable:
                where = expected[ident]
                print('    %s  (%s, budget %s%%)'
                      % (ident, where['area'], format_number(budget)))
                for judgement in problems:
                    for line in wrap(judgement['text'], '      ', '      ', width=98):
                        print(line)
                report['ungateable'].append({'platform': platform, 'group': where['group'],
                                             'area': where['area'], 'metric': ident,
                                             'noisePct': budget,
                                             'findings': [j['text'] for j in problems]})
            print('')

        if missing_here:
            # An id whose manifest entry declares what the session must provide
            # is not a coverage gap when the suite reported exactly that it could
            # not run here: the declaration is what lets the gate relax it by
            # name instead of failing the run or, worse, passing a metric that
            # measured nothing. A declared id with no skip note is still a gap,
            # because then nothing explains its absence.
            gaps = []
            relaxed = []
            for ident in missing_here:
                where = expected[ident]
                reason = skips.get((platform, where['area']))
                if where['requires'] and reason is not None:
                    relaxed.append((ident, where, reason))
                else:
                    gaps.append(ident)
            if relaxed:
                report['relaxedCounts'][platform] = len(relaxed)
                print('  not measurable in this session for %s (%d)' % (platform, len(relaxed)))
                for ident, where, reason in relaxed:
                    print('    %s  requires %s' % (ident, ', '.join(where['requires'])))
                    for line in wrap(reason, '      suite:  ', ' '*14, width=98):
                        print(line)
                    report['relaxed'].append({'platform': platform, 'group': where['group'],
                                              'area': where['area'], 'metric': ident,
                                              'requires': where['requires'],
                                              'reason': reason})
                print('')
            if gaps:
                incomplete = True
                report['missingCounts'][platform] = len(gaps)
                print('  coverage gaps for %s (%d)' % (platform, len(gaps)))
                for ident in gaps:
                    where = expected[ident]
                    print('    %s  (%s)' % (where['area'], where['executable'] or 'unknown'))
                    print('      metric: %s' % ident)
                    for line in wrap(where['why'], '      why:    ', ' '*14, width=98):
                        print(line)
                    report['missing'].append({'platform': platform, 'group': where['group'],
                                              'area': where['area'], 'metric': ident,
                                              'why': where['why'],
                                              'executable': where['executable']})
                print('')

    registered = set(expected)
    for (impl, ident) in sorted(metrics):
        if ident not in registered:
            report['unknownMetrics'].append({'platform': impl, 'metric': ident})
            print('warning: %s %s is not in the manifest: an unregistered metric id '
                  'has no baseline contract' % (impl, ident))

    warnings = []
    for platform in arguments.require_platform:
        for ident in manifest['ordered']:
            appearances = metrics.get((platform, ident))
            if not appearances:
                continue
            findings, source = metric_findings(appearances, arguments.min_samples)
            if findings:
                warnings.append({'platform': platform, 'metric': ident,
                                 'findings': findings, 'file': source})
    for warning in warnings:
        print('%s: %s %s: %s%s'
              % ('fail' if arguments.strict else 'warning', warning['platform'],
                 warning['metric'], '; '.join(warning['findings']),
                 ('  [%s]' % os.path.basename(warning['file'])) if warning['file'] else ''))
    report['warnings'] = warnings
    if report['unknownMetrics']:
        # An id the manifest does not name cannot be required, but it is also
        # not held to a contract: under --strict that is a finding.
        if arguments.strict:
            incomplete = True
        print('')

    strict_failure = bool(arguments.strict and (warnings or report['unknownMetrics']))
    failed = incomplete or strict_failure
    report['verdict'] = 'fail' if failed else 'pass'

    print('')
    if failed:
        reasons = []
        for platform in arguments.require_platform:
            count = report['missingCounts'].get(platform, 0)
            if count:
                reasons.append('%s missing %d' % (platform, count))
        if arguments.strict and warnings:
            reasons.append('%d thin or empty metric(s)' % len(warnings))
        if arguments.strict and report['unknownMetrics']:
            reasons.append('%d metric id(s) outside the manifest'
                           % len(report['unknownMetrics']))
        print('coverage: FAIL (%s)' % ', '.join(reasons))
    else:
        if report['ungateable']:
            print('coverage: PASS (%d metric(s) on %s; %d measured but not gateable, named '
                  'above: their verdict is the comparison\'s to give)'
                  % (len(expected), ', '.join(arguments.require_platform),
                     len(report['ungateable'])))
        else:
            print('coverage: PASS (%d metric(s) on %s)'
                  % (len(expected), ', '.join(arguments.require_platform)))

    if arguments.json:
        try:
            write_json(arguments.json, report)
        except InputError as error:
            sys.stderr.write('bench_coverage: %s\n' % error)
            return 2
        print('json:     %s' % arguments.json)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
