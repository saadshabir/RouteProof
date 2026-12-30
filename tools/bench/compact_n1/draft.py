"""Lossless size experiment on trusted, freshly generated N-1 results only."""
from copy import deepcopy
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tests/reference'))
from check_replay import add_result_hashes, digest

KIND = 'n-1-compact'
STATE_FIELDS = {'link': 'administratively_up_links', 'router': 'available_routers'}


def plan_for(scenario):
    up = {r['id'] for r in scenario['routers'] if r['initial_state'] == 'up'}
    links = [{'kind': 'link', 'target': link['id']} for link in scenario['links']
             if link['initial_state'] == 'up' and link['a'] in up and link['b'] in up]
    return links + [{'kind': 'router', 'target': r} for r in sorted(up)]


def projection(document, compact):
    # Share immutable route rows. Only findings need new stamps and argv.
    result = dict(document)
    stamp = result.pop('canonical_sha256')
    result['assertions'] = deepcopy(result['assertions'])
    argv = ['routeproof', 'n-1', '<scenario>', '--out', '<output>']
    for record in result['assertions']:
        for finding in record['findings']:
            if finding.pop('result_sha256') != stamp:
                raise ValueError('finding digest mismatch')
            if finding['reproduction_argv'] != argv + (['--compact'] if compact else []):
                raise ValueError('unexpected reproduction arguments')
    if digest(result) != stamp:
        raise ValueError('document digest mismatch')
    for record in result['assertions']:
        for finding in record['findings']:
            finding['reproduction_argv'] = argv if compact else argv + ['--compact']
    return result


def key(row):
    return row['router'], row['prefix']


def index(rows):
    entries = {key(row): row for row in rows}
    if len(entries) != len(rows) or list(entries) != sorted(entries):
        raise ValueError('duplicate or unordered route key')
    return entries


def pack(full, scenario):
    doc = projection(full, compact=False)
    if doc.pop('schema_version') != 1 or doc.pop('analysis_mode') != 'n-1':
        raise ValueError('expected N-1 result v1')
    snapshots = doc.pop('snapshots')
    baseline = snapshots[0] if snapshots else None
    rows = index(baseline['routes']) if baseline else {}
    deltas = []
    for snapshot in snapshots[1:]:
        current = index(snapshot['routes'])
        # Removing edges or routers cannot introduce a reachable prefix.
        if not current.keys() <= rows.keys():
            raise ValueError('unexpected route addition')
        deltas.append({
            'snapshot_id': snapshot['id'],
            'changed': [row for k, row in current.items() if row != rows[k]],
            'withdrawn': [{'router': r, 'prefix': p} for r, p in rows if (r, p) not in current],
        })
    plan = plan_for(scenario)
    doc.update(kind=KIND, compact_version=1, baseline=baseline, deltas=deltas, plan=plan,
               assertion_ids=[a['id'] for a in scenario['assertions']],
               requested_snapshots=len(plan) + 1, completed_snapshots=len(snapshots))
    add_result_hashes(doc)
    return doc


def reconstruct(baseline, rows, failure, event, delta):
    changed, withdrawn = index(delta['changed']), index(delta['withdrawn'])
    if (changed.keys() & withdrawn.keys() or not (changed.keys() | withdrawn.keys()) <= rows.keys()
            or any(row == rows[k] for k, row in changed.items())):
        raise ValueError('conflicting, unknown or redundant delta')
    state = {field: baseline[field].copy() for field in STATE_FIELDS.values()}
    state[STATE_FIELDS[failure['kind']]].remove(failure['target'])
    state['routes'] = [changed.get(k, row) for k, row in rows.items() if k not in withdrawn]
    stamp = digest(state)
    if (stamp != event['snapshot_sha256'] or len(state['routes']) != event['route_entries']
            or sum(len(row['next_hops']) for row in state['routes']) != event['next_hop_references']):
        raise ValueError('reconstructed state mismatch')
    return dict(state, sha256=stamp, id=delta['snapshot_id'], event_id=event['id'], sequence=event['sequence'])


def expand(compact, scenario):
    doc = projection(compact, compact=True)
    if doc.pop('kind') != KIND or doc.pop('compact_version') != 1:
        raise ValueError('wrong compact format')
    if not doc.get('model') == scenario['model'] == 'ospf_spf_v1':
        raise ValueError('unsupported or mismatched model')
    if (doc.get('scenario_name') != scenario['name'] or doc.get('scenario_sha256') != digest(scenario)
            or doc.get('events_sha256') != digest(scenario['events'])
            or doc.get('assertions_sha256') != digest(scenario['assertions'])):
        raise ValueError('scenario metadata mismatch')
    plan, ids = doc.pop('plan'), doc.pop('assertion_ids')
    if plan != plan_for(scenario) or ids != [a['id'] for a in scenario['assertions']]:
        raise ValueError('wrong coverage domain')
    baseline, deltas = doc.pop('baseline'), doc.pop('deltas')
    report = doc['resilience']
    done = len(deltas)
    count = done + int(baseline is not None)
    if (not done == len(report['cases']) == len(doc['events']) == report['completed_cases']
            or done > len(plan) or (done and baseline is None)
            or report['requested_cases'] != len(plan) or doc['requested_snapshots'] != len(plan) + 1
            or doc['completed_snapshots'] != count or len(doc['assertions']) != count * len(ids)):
        raise ValueError('coverage mismatch')
    if doc['status'] != 'incomplete':
        if count != len(plan) + 1 or 'incomplete_reason' in doc:
            raise ValueError('false completion')
        del doc['completed_snapshots'], doc['requested_snapshots']
    elif not doc.get('incomplete_reason'):
        raise ValueError('missing interruption reason')

    snapshots = [baseline] if baseline else []
    rows = index(baseline['routes']) if baseline else {}
    for i, delta in enumerate(deltas):
        event, case = doc['events'][i], report['cases'][i]
        if (case['failure'] != plan[i] or case['snapshot_id'] != delta['snapshot_id']
                or delta['snapshot_id'] != f'event-{i+1}' or event['id'] != f'n-1-{i+1}'
                or event['sequence'] != i + 1 or event['type'] != plan[i]['kind'] + '_down'):
            raise ValueError('case identity mismatch')
        snapshots.append(reconstruct(baseline, rows, plan[i], event, delta))
    doc.update(schema_version=1, analysis_mode='n-1', snapshots=snapshots)
    add_result_hashes(doc)
    return doc
