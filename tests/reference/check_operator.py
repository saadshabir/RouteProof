#!/usr/bin/env python3
"""Exercise the documented operator workflow and verify its underlying snapshots."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import check_replay
import check_single_failures

EXAMPLES = Path(__file__).resolve().parents[2] / 'examples'


def cli(*args, code=0):
    result = subprocess.run([sys.argv[1], *map(str, args)], text=True, capture_output=True, timeout=10)
    assert result.returncode == code, (args, result.returncode, result.stdout, result.stderr)
    return result


def routes(file, source, address, code=0):
    return cli('routes', file, '--from', source, '--to', address, code=code).stdout


def check_impacts(saved, overview):
    original = json.loads(saved.read_bytes())
    path = saved.with_name('supplied.json')

    def supplied(mutate):
        result = check_replay.result_without_hashes(original)
        mutate(result['resilience']['cases'])
        check_replay.add_result_hashes(result)
        path.write_bytes(check_replay.canonical(result))

    def reorder(cases):
        for case in cases:
            case['unreachable_routes'].reverse()
            case['redundancy_reductions'].reverse()

    supplied(reorder)
    assert cli('summary', path, '--human').stdout == overview

    def move_losses(cases):
        first, tail = cases[0], cases[5]
        first['unreachable_routes'], tail['unreachable_routes'] = tail['unreachable_routes'], []

    def duplicate_loss(cases):
        losses = cases[5]['unreachable_routes']
        losses[-1] = losses[0]

    for mutate in [
            move_losses, duplicate_loss,
            lambda cases: cases[5]['unreachable_routes'].pop(),
            lambda cases: cases[5]['unreachable_routes'][0].update(origin='r3'),
            lambda cases: cases[6]['unreachable_routes'].append(cases[5]['unreachable_routes'][0]),
            lambda cases: cases[0]['redundancy_reductions'].clear(),
            lambda cases: cases[0]['redundancy_reductions'][0].update(source='r1'),
            lambda cases: cases[0]['redundancy_reductions'][0].update(baseline_next_hops=4),
            lambda cases: cases[0]['redundancy_reductions'][0].update(remaining_next_hops=1),
            lambda cases: cases[0]['redundancy_reductions'][0].update(redundancy_lost=True),
            lambda cases: cases[5]['redundancy_reductions'][0].update(reachable=True)]:
        supplied(mutate)
        for args in [('summary', path), ('summary', path, '--human'), ('explain', path, '--first'),
                     ('explain', path, '--assertion', 'r0-to-r4'), ('compare', saved, path)]:
            assert not cli(*args, code=2).stdout


def check_sweep_routes(saved, overview):
    # Use the sweep without assertions so only the route table changes.
    original = json.loads(saved.read_bytes())
    baseline = original['snapshots'][0]['routes']
    remote = next(row for row in baseline if row['router'] == 'r0')
    connected = next(row for row in baseline if row['router'] == 'r4')
    path = saved.with_name('supplied.json')

    def supplied(target, extra=None):
        result = check_replay.result_without_hashes(original)
        index = next(i for i, case in enumerate(result['resilience']['cases'])
                     if case['failure']['target'] == target)
        snapshot = result['snapshots'][index + 1]
        rows = snapshot['routes']
        rows.reverse()
        if extra is not None:
            rows.append(extra)
        state = {k: snapshot[k] for k in ('available_routers', 'administratively_up_links', 'routes')}
        snapshot['sha256'] = check_replay.digest(state)
        result['events'][index].update(snapshot_sha256=snapshot['sha256'], route_entries=len(rows),
                                       next_hop_references=sum(len(row['next_hops']) for row in rows))
        check_replay.add_result_hashes(result)
        path.write_bytes(check_replay.canonical(result))

    supplied('l0')
    assert cli('summary', path, '--human').stdout == overview
    for target, row in [('r0', remote), ('r4', remote), ('r4', connected)]:
        supplied(target, row)
        assert 'failed endpoint' in cli('summary', path, code=2).stderr
    # A new key sorted inside the baseline and one beyond its last row.
    for row in (remote, connected):
        supplied('l0', dict(row, prefix='10.0.3.0/24'))
        assert 'unexpected N-1 route' in cli('summary', path, code=2).stderr


def run(directory):
    diamond = EXAMPLES / 'diamond-failures.yaml'
    shared = EXAMPLES / 'shared-downstream.yaml'
    parallel = EXAMPLES / 'routing/parallel-asymmetric.json'
    choice = routes(shared, 'r0', '10.0.2.1')
    assert 'Distance 7 + stub 3 = metric 10' in choice and 'Selected interfaces 3' in choice
    assert 'Selected via r1 on l0@r0  outbound 1, reverse 7  distance 1 + 6 = 7' in choice
    assert 'Selected via r1 on l1@r0  outbound 1, reverse 3' in choice
    assert 'Selected via r2 on l2@r0  outbound 2, reverse 1  distance 2 + 5 = 7' in choice
    assert 'Connected  metric 0, protocol cost 3' in routes(shared, 'r4', '10.0.2.1')
    reverse = routes(parallel, 'r1', '10.0.0.1')
    assert 'Unselected via r0 on l0@r1  outbound 7, reverse 2  distance 7 + 0 = 7 (higher cost)' in reverse
    assert 'Selected via r0 on l1@r1  outbound 3, reverse 2  distance 3 + 0 = 3' in reverse
    endpoints = json.loads(parallel.read_bytes())
    unavailable = directory / 'unavailable.json'
    endpoints['routers'][2]['initial_state'] = 'down'
    unavailable.write_text(json.dumps(endpoints))
    assert 'Destination origin down' in routes(unavailable, 'r0', '10.0.2.1')
    assert 'Source down' in routes(unavailable, 'r2', '10.0.2.1')
    assert 'neighbor down' in routes(unavailable, 'r0', '10.0.1.1')
    for source, address in [('unknown', '10.0.2.1'), ('r0', '10.0.02.1'), ('r0', '10.0.3.1')]:
        assert not routes(shared, source, address, code=2)
    assert not cli('routes', shared, '--from', 'r0', code=2).stdout

    normalized = json.loads(cli('validate', shared, '--normalized').stdout)
    for mode, verify in [('simulate', check_replay.verify), ('n-1', check_single_failures.verify)]:
        out = directory / mode
        cli(mode, shared, '--out', out, code=1)
        saved = out / 'result.json'
        verify(json.loads(saved.read_bytes()), normalized)
        first = cli('explain', saved, '--first', code=1).stdout
        overview = cli('summary', saved, '--human').stdout
        assert overview.startswith(first) and 'Requirement r0-to-r4' in first
        assert 'link l5 down' in first and 'via r1 on l1@r0' in first
        if mode == 'simulate':
            assert 'event-6  link_down (no-op) [repeat]' in overview
            assert 'event-15  link l5 up [restore-tail]  pass' in overview
            assert 'destination outage r0-to-r4' in overview and 'excluded' not in overview
        else:
            assert 'Independent failures 11/11' in overview and 'ECMP first-hop reductions 18' in overview
            assert 'Baseline failures 0  Network failures 2  Endpoint outages 2 (excluded)' in overview
            assert 'link l5 down [n-1-6]  network failure r0-to-r4  routes lost 8' in overview
            assert 'router r3 down [n-1-10]  network failure r0-to-r4  routes lost 6' in overview
            assert 'source outage (excluded)' in overview and 'destination outage (excluded)' in overview
            check_impacts(saved, overview)

    replay = directory / 'diamond'
    cli('simulate', diamond, '--out', replay, code=1)
    saved = replay / 'result.json'
    first = cli('explain', saved, '--first', code=1).stdout
    assert 'event-2  link cd down [fail-cd]' in first and 'a (up) -> 10.10.4.1' in first
    assert 'baseline route  ospf, metric 3' in first and 'event-2 route absent' in first
    assert 'link bd down since event-1' in first and 'link cd down since event-2' in first
    assert 'Source component a b c' in first and 'event-4' not in first

    external = check_replay.result_without_hashes(json.loads(saved.read_bytes()))
    external['events'][1]['id'] = external['snapshots'][2]['event_id'] = 'bad\x1b\x7f\x9b\u202e'
    external['assertions'][2]['findings'][0]['event_id'] = external['events'][1]['id']
    check_replay.add_result_hashes(external)
    saved.write_bytes(check_replay.canonical(external))
    for cmd, option in [('explain', '--first'), ('summary', '--human')]:
        report = cli(cmd, saved, option, code=int(cmd == 'explain')).stdout
        assert r'bad\u001b\u007f\u009b\u202e' in report

    sweep = directory / 'surviving'
    cli('n-1', diamond, '--out', sweep)
    first = cli('explain', sweep / 'result.json', '--first').stdout
    assert 'First excluded endpoint outage' in first and 'Network failures 0' in first

    # Duplicating the tail protects against all link failures. The sweep
    # encounters an excluded source outage before it loses the transit router.
    redundant = directory / 'redundant.json'
    links = normalized['links']
    redundant.write_text(json.dumps({**normalized, 'links': links + [{**links[5], 'id': 'l6'}]}))
    transit = directory / 'transit'
    cli('n-1', redundant, '--out', transit, code=1)
    first = cli('explain', transit / 'result.json', '--first', code=1).stdout
    assert 'router r3 down since event-11' in first and 'router r0 down' not in first
    assert 'link l3 blocked by an unavailable endpoint' in first

    source = directory / 'empty.json'
    normalized['assertions'] = []
    source.write_text(json.dumps(normalized))
    empty = directory / 'empty'
    assert 'no reachability requirements' in cli('n-1', source, '--out', empty).stderr
    assert 'no reachability requirements' in cli('simulate', source, '--out', directory / 'unchecked').stderr
    overview = cli('summary', empty / 'result.json', '--human').stdout
    assert 'Declared requirements 0' in overview and 'No reachability requirements were evaluated' in overview
    assert 'routes lost 8' in overview and 'All retained checks passed' not in overview
    check_sweep_routes(empty / 'result.json', overview)

    normalized['links'][5]['initial_state'] = 'down'
    source.write_text(json.dumps(normalized))
    assert 'No route' in routes(source, 'r0', '10.0.2.1')
    assert 'link down' in routes(source, 'r3', '10.0.2.1')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as temporary:
        run(Path(temporary))
