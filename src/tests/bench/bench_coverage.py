"""Checks benchmark results against the coverage contract in bench_manifest.json.

  python bench_coverage.py --manifest PATH --results FILE [FILE ...]
                           [--require-platform native] [--require-platform dxup]
                           [--min-samples 5] [--max-spread 10] [--strict] [--json OUT]

The manifest names every risk a performance change can introduce and the metric
ids that prove the risk was measured. A run missing an id is reported under its
area, with the reason, so a benchmark that stopped running cannot pass as "no
regression": silence is the failure this tool exists to catch.

Exit codes: 0 every required platform measured every metric, 1 coverage is
incomplete (or a --strict finding failed), 2 usage error or unreadable input.
"""
import argparse
import json
import math
import os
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
            ids = []
            for ident in area.get('metrics') or []:
                if ident in expected:
                    raise InputError('%s: metric id %s appears in areas %s and %s'
                                     % (path, ident, expected[ident]['area'], area_id))
                expected[ident] = {'group': group_id, 'area': area_id,
                                   'why': area.get('why', ''),
                                   'requires': area.get('requires') or [],
                                   'executable': group.get('executable', '')}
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


def metric_findings(appearances, min_samples, max_spread):
    """The warnings one measured metric earned, and the file they came from."""
    findings = []
    worst_count = None
    worst_count_file = None
    worst_spread = None
    worst_spread_file = None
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
        elif worst_spread is None or spread > worst_spread:
            worst_spread = spread
            worst_spread_file = appearance['file']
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
    elif worst_spread is not None and worst_spread > max_spread:
        findings.append('spread %s%% > %s%%' % (format_number(worst_spread),
                                                format_number(max_spread)))
    if missing_median_file is not None:
        findings.append('median missing or not a finite number: the metric measured '
                        'nothing a comparison could gate')
    if zero_file is not None:
        findings.append('median 0: the metric measured nothing')
    files = [worst_count_file, worst_spread_file, missing_count_file, bad_spread_file,
             missing_median_file, zero_file]
    files = [name for name in files if name]
    return findings, (files[0] if files else None)


def format_number(value):
    return ('%.6g' % value) if isinstance(value, float) else str(value)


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
                        help='spreadPct above which a metric is noise (default %g)'
                             % DEFAULT_MAX_SPREAD)
    parser.add_argument('--strict', action='store_true',
                        help='treat warnings as coverage failures')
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
        for ident in manifest['ordered']:
            appearances = metrics.get((platform, ident))
            if not appearances:
                continue
            measured[ident] = {
                'appearances': len(appearances),
                'count': min(appearance.get('count') or 0 for appearance in appearances),
                'spreadPct': max(appearance.get('spreadPct') or 0.0
                                 for appearance in appearances),
            }
        report['platforms'][platform] = {'groups': rows, 'metrics': measured}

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
            findings, source = metric_findings(appearances, arguments.min_samples,
                                              arguments.max_spread)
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
            reasons.append('%d noisy or thin metric(s)' % len(warnings))
        if arguments.strict and report['unknownMetrics']:
            reasons.append('%d metric id(s) outside the manifest'
                           % len(report['unknownMetrics']))
        print('coverage: FAIL (%s)' % ', '.join(reasons))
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
