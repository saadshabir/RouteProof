#!/usr/bin/env python3
"""Compare routing time and canonical bytes at the default SPF scratch threshold."""
import argparse
import json
from pathlib import Path
from statistics import median
import subprocess
import tempfile


def hub(name, endpoint, *, link_up=False, peer_down=False, extra_router=False):
    # 4,000,000 // 2,001 = 1,999. Adding one isolated available router
    # lowers the safe degree to 1,998 without changing any usable arcs.
    count = 2002 + int(peer_down or extra_router)
    routers = [{'id': f'r{i:04}', 'router_id': f'10.0.{i // 256}.{i % 256}'}
               for i in range(1, count + 1)]
    if peer_down:
        routers[-1]['initial_state'] = 'down'
    links = [{'id': f'l{i:04}', 'a': 'r0001', 'b': f'r{i:04}', 'cost_ab': 1, 'cost_ba': 1}
             for i in range(2, 2001)]
    links.append({'id': 'extra', 'a': endpoint, 'b': routers[-1]['id'],
                  'cost_ab': 1, 'cost_ba': 2, 'initial_state': 'up' if link_up else 'down'})
    return {
        'schema_version': 1, 'model': 'ospf_spf_v1', 'name': name,
        'routers': routers, 'links': links,
        'prefixes': [{'prefix': '172.16.0.0/24', 'origin': 'r0002', 'stub_cost': 1}],
        'events': [], 'assertions': [],
    }


def measure(binaries, path, repeats):
    samples = [[] for _ in binaries]
    expected = None
    for run in range(repeats + 1):
        for i in (range(len(binaries)) if run % 2 == 0 else reversed(range(len(binaries)))):
            proc = subprocess.run([binaries[i], 'routes', path, '--timing'],
                                  capture_output=True, check=True, timeout=60)
            if expected is None:
                expected = proc.stdout
            elif proc.stdout != expected:
                raise RuntimeError(f'canonical routes changed for {path} with {binaries[i]}')
            if run:
                samples[i].append(json.loads(proc.stderr)['baseline_compute_ns'])
    return json.loads(expected)['routes'], [round(median(ns) / 1e6, 4) for ns in samples]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binaries', type=Path, nargs='+')
    parser.add_argument('--repeats', type=int, default=5)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error('--repeats must be positive')
    binaries = [p.resolve() for p in args.binaries]
    print('workload routes', *(f'median_ms[{binary}]' for binary in binaries))
    with tempfile.TemporaryDirectory() as tmp:
        baseline = None
        for case in (hub('control', 'r0003'), hub('link-down', 'r0001'),
                     hub('peer-down', 'r0001', link_up=True, peer_down=True),
                     hub('isolated', 'r0003', extra_router=True), hub('active', 'r0001', link_up=True)):
            path = Path(tmp) / (case['name'] + '.json')
            path.write_text(json.dumps(case))
            rows, times = measure(binaries, path, args.repeats)
            if baseline is None:
                baseline = rows
            if len(rows) != 2000 + (case['name'] == 'active') or rows[:2000] != baseline:
                raise RuntimeError(f'unexpected star routes for {path}')
            print(case['name'], len(rows), *times, flush=True)


if __name__ == '__main__':
    main()
