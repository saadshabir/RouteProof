#!/usr/bin/env python3
"""Time saved-result CLI commands on identical bytes across one or more builds."""
import argparse
import json
from pathlib import Path
from statistics import median
import subprocess
import tempfile
import time

from generate import generate, read_json


def fixed_volume(width):
    # One connected route per prefix. Repeated router_up events are no-ops.
    return {
        'schema_version': 1, 'model': 'ospf_spf_v1', 'name': f'width-{width}',
        'routers': [{'id': 'r0', 'router_id': '0.0.0.1', 'initial_state': 'up'}],
        'links': [],
        'prefixes': [{'prefix': f'10.{i // 256}.{i % 256}.0/24', 'origin': 'r0', 'stub_cost': 1}
                     for i in range(width)],
        'events': [{'id': f'up-{i}', 'seq': i, 'at_ns': i, 'type': 'router_up', 'router': 'r0'}
                   for i in range(1, 16384 // width)],
        'assertions': [{'id': 'connected', 'type': 'must_reach', 'source': 'r0',
                        'destination': '10.0.0.1', 'scope': 'every_snapshot', 'quantifier': 'all'}],
    }


def measure(binaries, args, expected_code, repeats):
    expected = None
    times = [[] for _ in binaries]
    for run in range(repeats + 1):  # First run warms each binary and the file cache.
        for i, binary in enumerate(binaries):
            start = time.perf_counter_ns()
            proc = subprocess.run([binary, *args], capture_output=True, timeout=60)
            elapsed = (time.perf_counter_ns() - start) / 1e6
            if proc.returncode != expected_code or not proc.stdout:
                raise RuntimeError((binary, args, proc.returncode, proc.stderr))
            if expected is None:
                expected = proc.stdout, proc.stderr
            elif expected != (proc.stdout, proc.stderr):
                raise RuntimeError(f'output changed for {binary} {args}')
            if run:
                times[i].append(elapsed)
    return [round(median(samples), 2) for samples in times]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binaries', type=Path, nargs='+')
    parser.add_argument('--repeats', type=int, default=5)
    options = parser.parse_args()
    if options.repeats < 1:
        parser.error('--repeats must be positive')
    binaries = [p.resolve() for p in options.binaries]
    profile = read_json(Path(__file__).resolve().parents[2] / 'benchmarks/profiles/scaling.json')
    ring = generate(next(cell for cell in profile['cells'] if cell['id'] == 'ring-64'))
    print('workload command bytes', *(f'median_ms[{binary}]' for binary in binaries))
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / 'scenario.json'
        cases = [fixed_volume(w) for w in (1024, 4096, 8192, 16384)]
        for case in [*cases, ring]:
            source.write_text(json.dumps(case))
            out = Path(tmp) / case['name']
            run = subprocess.run([binaries[0], 'simulate', source, '--out', out], capture_output=True, timeout=60)
            if run.returncode != (1 if case is ring else 0):
                raise RuntimeError(run.stderr)
            result = out / 'result.json'
            if case is not ring:
                snapshots = json.loads(result.read_bytes())['snapshots']
                width = len(case['prefixes'])
                if len(snapshots) * width != 16384 or any(len(s['routes']) != width for s in snapshots):
                    raise RuntimeError(f'unexpected route volume for {case["name"]}')
            commands = [('explain', result, '--assertion', case['assertions'][0]['id'])]
            if case is ring:
                commands.extend([('compare', result, result, '--to', 'event-1'), ('summary', result)])
            for args in commands:
                code = run.returncode if args[0] == 'explain' else 0
                times = measure(binaries, args, code, options.repeats)
                print(case['name'], args[0], result.stat().st_size, *times, flush=True)


if __name__ == '__main__':
    main()
