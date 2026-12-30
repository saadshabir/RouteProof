#!/usr/bin/env python3
"""Measure draft bytes, round-trip v1, and check reconstructed sweeps independently."""
import argparse
from copy import deepcopy
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from draft import expand, pack
from check_replay import add_result_hashes, canonical, result_without_hashes
from check_single_failures import verify

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent))
from generate import generate, read_json


def schema_validator():
    # Optional external check. The normal experiment uses the standard library.
    from jsonschema import Draft202012Validator
    from referencing import Registry, Resource
    v1 = read_json(ROOT / 'schemas/result-v1.schema.json')
    registry = Registry().with_resource(v1['$id'], Resource.from_contents(v1))
    schema = read_json(HERE / 'draft-v1.schema.json')
    Draft202012Validator.check_schema(schema)
    return Draft202012Validator(schema, registry=registry)


def check_mutations(compact, scenario):
    # Recompute the document and witness digests after every edit.
    def omit_change(doc):
        next(d for d in doc['deltas'] if d['changed'])['changed'].pop()

    def conflict(doc):
        delta = next(d for d in doc['deltas'] if d['changed'])
        row = delta['changed'][0]
        delta['withdrawn'].append({'router': row['router'], 'prefix': row['prefix']})

    def duplicate(doc):
        delta = next(d for d in doc['deltas'] if d['withdrawn'])
        delta['withdrawn'].append(delta['withdrawn'][0])

    for edit in (omit_change, conflict, duplicate, lambda d: d['plan'].reverse(),
                 lambda d: d['deltas'].pop(), lambda d: d['assertions'].pop(),
                 lambda d: d['resilience']['cases'][0]['failure'].update(target='wrong')):
        doc = result_without_hashes(compact)
        edit(doc)
        add_result_hashes(doc)
        try:
            expand(doc, scenario)
        except ValueError:
            continue
        raise AssertionError('accepted inconsistent evidence')


def measure(raw, scenario, label, validator, out, *, cli_exit=None, expect_incomplete=False):
    full = json.loads(raw)
    status = full['status']
    if expect_incomplete:
        assert status == 'incomplete' and cli_exit == 3, (label, status, cli_exit)
    else:
        assert status in ('pass', 'fail'), (label, status)
        # The reference helper exits zero for either complete verdict.
        if cli_exit is not None:
            assert cli_exit == (0 if status == 'pass' else 1), (label, status, cli_exit)
    compact = pack(full, scenario)
    del full
    encoded = canonical(compact) + b'\n'
    if validator:
        validator.validate(compact)
    restored = expand(json.loads(encoded), scenario)
    assert canonical(restored) + b'\n' == raw, label
    if not expect_incomplete:
        verify(restored, scenario)
    if label == 'shared-downstream':
        check_mutations(compact, scenario)
        check_early_stop(restored, scenario, validator)
    if out:
        (out / (label + '.json')).write_bytes(encoded)
    changed = sum(len(d['changed']) for d in compact['deltas'])
    withdrawn = sum(len(d['withdrawn']) for d in compact['deltas'])
    cases = len(compact['deltas'])
    print(label, restored['status'], f"{cases}/{len(compact['plan'])}", len(raw), len(encoded),
          changed, withdrawn, flush=True)
    return restored


def check_early_stop(complete, scenario, validator):
    # Synthetic publication cutoffs before baseline and before the first case.
    for count in (0, 1):
        partial = result_without_hashes(complete)
        partial.update(status='incomplete', incomplete_reason='snapshot budget exceeded',
                       completed_snapshots=count, requested_snapshots=len(complete['snapshots']),
                       snapshots=partial['snapshots'][:count], events=[],
                       assertions=partial['assertions'][:count * len(scenario['assertions'])])
        partial['resilience'].update(cases=[], completed_cases=0)
        add_result_hashes(partial)
        packed = pack(partial, scenario)
        if validator:
            validator.validate(packed)
        assert expand(packed, scenario) == partial
        forged = result_without_hashes(packed)
        forged.pop('incomplete_reason')
        forged['status'] = 'pass'
        add_result_hashes(forged)
        try:
            expand(forged, scenario)
        except ValueError:
            continue
        raise AssertionError('accepted truncated sweep as complete')


def check_prefix(partial, complete):
    # Compare the interrupted run with exactly the same prefix of the
    # oracle-checked full sweep, including every assertion and witness.
    assert partial['status'] == 'incomplete' and complete['status'] in ('pass', 'fail')
    for field in ('schema_version', 'analysis_mode', 'model', 'scenario_name',
                  'scenario_sha256', 'events_sha256', 'assertions_sha256'):
        assert partial[field] == complete[field], field
    count = partial['completed_snapshots']
    assert count < partial['requested_snapshots'] == len(complete['snapshots'])
    assert count == 76 and partial['incomplete_reason'] == 'canonical output byte budget exceeded'
    assert partial['snapshots'] == complete['snapshots'][:count]
    assert partial['events'] == complete['events'][:count - 1]
    report = deepcopy(complete['resilience'])
    report['cases'] = report['cases'][:count - 1]
    report['completed_cases'] = count - 1
    assert partial['resilience'] == report
    checks = deepcopy(complete['assertions'][:len(partial['assertions'])])
    for record in checks:
        for finding in record['findings']:
            finding['result_sha256'] = partial['canonical_sha256']
    assert partial['assertions'] == checks


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    # Path drops a leading ./, turning an explicit executable into a PATH lookup.
    parser.add_argument('binary')
    parser.add_argument('--reference', help='include ring-64 with the full v1 reference helper')
    parser.add_argument('--schema', action='store_true', help='also validate with jsonschema and referencing')
    parser.add_argument('--out', type=Path, help='save draft documents in a new directory')
    return parser.parse_args(argv)


def main():
    if not __debug__:
        raise SystemExit('Run without -O to enable reference checks')
    args = parse_args()
    validator = schema_validator() if args.schema else None
    if args.out:
        args.out.mkdir(parents=True, exist_ok=False)
    print('workload status cases v1_bytes draft_bytes changed withdrawn')
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        sources = [ROOT / 'examples/diamond-failures.yaml', ROOT / 'examples/shared-downstream.yaml',
                   *sorted((ROOT / 'examples/routing').glob('*.json'))]
        disconnected = read_json(ROOT / 'examples/routing/disconnected.json')
        disconnected['assertions'] = [{'id': 'partition', 'type': 'must_reach', 'source': 'r0',
                                       'destination': '10.0.3.1', 'quantifier': 'all', 'scope': 'every_snapshot'}]
        sources.append(directory / 'baseline-failure.json')
        sources[-1].write_bytes(canonical(disconnected))
        cells = read_json(ROOT / 'benchmarks/profiles/scaling.json')['cells']
        for name in ['ring-all-assertions'] + (['ring-64'] if args.reference is not None else []):
            source = directory / (name + '.json')
            source.write_bytes(canonical(generate(next(c for c in cells if c['id'] == name))))
            sources.append(source)
        for source in sources:
            label = source.stem
            scenario = json.loads(subprocess.check_output([args.binary, 'validate', source, '--normalized']))
            target = directory / label
            run = subprocess.run([args.binary, 'n-1', source, '--out', target], capture_output=True)
            interrupted = label == 'ring-64'
            path = target / 'result.json'
            assert path.is_file(), run.stderr
            result = measure(path.read_bytes(), scenario, label, validator, args.out,
                             cli_exit=run.returncode, expect_incomplete=interrupted)
            if interrupted:
                raw = subprocess.check_output([args.reference, source])
                complete = measure(raw, scenario, 'ring-64-full', validator, args.out)
                check_prefix(result, complete)


if __name__ == '__main__':
    main()
