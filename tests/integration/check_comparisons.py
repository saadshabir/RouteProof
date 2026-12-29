#!/usr/bin/env python3
"""Check semantic comparison and summary through the public CLI."""
import copy
import hashlib
import json
from pathlib import Path
import resource
import signal
import subprocess
import sys
import tempfile

if not __debug__:
    raise SystemExit('Comparison checks require assertions. Remove -O/-OO and unset PYTHONOPTIMIZE.')


def cli(binary, *args, code=0):
    result = subprocess.run([binary, *map(str, args)], capture_output=True, text=True, timeout=20)
    assert result.returncode == code, (args, result.returncode, result.stdout, result.stderr)
    return result.stdout


def write_json(path, document):
    path.write_text(json.dumps(document), encoding="utf-8")
    return path


def rehash(document):
    # Update the saved result digest using the canonical projection.
    document.pop("canonical_sha256")
    for record in document["assertions"]:
        for finding in record["findings"]:
            finding.pop("result_sha256")
    data = json.dumps(document, sort_keys=True, separators=(",", ":"), ensure_ascii=False)
    digest = hashlib.sha256(data.encode()).hexdigest()
    document["canonical_sha256"] = digest
    for record in document["assertions"]:
        for finding in record["findings"]:
            finding["result_sha256"] = digest


def check_write_failure(binary, diamond, result, directory):
    def limit_output():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (1024, 1024))

    output = directory / "truncated.json"
    for args in [("summary", result), ("compare", result, result, "--to", "event-2")]:
        with output.open("wb") as stream:
            process = subprocess.run([binary, *map(str, args)], stdout=stream, stderr=subprocess.PIPE,
                                     text=True, timeout=20, preexec_fn=limit_output)
        assert output.stat().st_size == 1024
        assert process.returncode == 3, (args, process.returncode, process.stderr)
        assert "could not write report to stdout" in process.stderr

    # A read-only descriptor also rejects short reports that fit in a buffer.
    with result.open("rb") as stream:
        for args in [("--version",), ("--help",), ("validate", diamond), ("validate", diamond, "--normalized"),
                     ("routes", diamond), ("explain", result, "--assertion", "a-to-d"),
                     ("routes", diamond, "--from", "a", "--to", "10.10.4.1"),
                     ("explain", result, "--first"), ("summary", result, "--human"),
                     *((cmd, diamond, "--out", directory / cmd) for cmd in ("simulate", "n-1", "bench-sample"))]:
            process = subprocess.run([binary, *args], stdout=stream, stderr=subprocess.PIPE, text=True, timeout=20)
            assert process.returncode == 3 and "could not write report to stdout" in process.stderr, args


def run(binary, diamond, directory):
    replay = directory / "replay"
    cli(binary, "simulate", diamond, "--out", replay, code=1)
    result = replay / "result.json"
    check_write_failure(binary, diamond, result, directory)

    def compare(old, new):
        return json.loads(cli(binary, "compare", result, result, "--from", old, "--to", new))

    delta = compare("baseline", "event-1")
    ecmp = {row["router"]: row for row in delta["ecmp_changes"]}
    # A shrinks to one branch, while B swaps its only next hop and pays more.
    assert ecmp["a"]["before_count"] == 2 and ecmp["a"]["after_count"] == 1
    assert ecmp["a"]["removed"][0]["link"] == "ab" and ecmp["a"]["added"] == []
    assert ecmp["b"]["before_count"] == ecmp["b"]["after_count"] == 1
    assert ecmp["b"]["removed"][0]["link"] == "bd" and ecmp["b"]["added"][0]["link"] == "ab"
    metric, = delta["metric_changes"]
    assert (metric["router"], metric["before"]["metric"], metric["after"]["metric"]) == ("b", 2, 4)

    delta = compare("event-1", "event-2")
    assert [route["router"] for route in delta["withdrawn_routes"]] == ["a", "b", "c"]
    failure, = delta["newly_failing_assertions"]
    assert (failure["assertion_id"], failure["source"], failure["kind"]) == ("a-to-d", "a", "no_route")
    reverse = compare("event-2", "event-1")
    assert reverse["added_routes"] == delta["withdrawn_routes"]
    assert reverse["recovered_assertions"] == ["a-to-d"]
    assert not any(compare("event-2", "event-2")["route_counts"].values())

    summary = json.loads(cli(binary, "summary", result))
    assert summary["status"] == "fail" and summary["completed_snapshots"] == summary["requested_snapshots"] == 6
    assert summary["comparison_basis"] == "previous_snapshot"
    assert summary["affected_routers"] == ["a", "b", "c", "d"]
    assert summary["affected_prefixes"] == ["10.10.4.0/24"]
    assert summary["assertion_evaluations"] == {"pass": 4, "fail": 2, "incomplete": 0}
    assert summary["newly_failing_assertion_transitions"] == summary["recovered_assertion_transitions"] == 2
    issue, = summary["affected_assertions"]
    assert issue["failed_snapshots"] == 2 and issue["first_failure_snapshot_id"] == "event-2"
    assert issue["last_failure_snapshot_id"] == "event-4"
    for transition in summary["timeline"]:
        delta = compare(transition["before_snapshot_id"], transition["after_snapshot_id"])
        assert transition["route_counts"] == delta["route_counts"]
        assert transition["newly_failing_assertions"] == [a["assertion_id"] for a in delta["newly_failing_assertions"]]
    assert summary["route_counts"] == {
        key: sum(step["route_counts"][key] for step in summary["timeline"]) for key in summary["route_counts"]
    }

    sweep = directory / "sweep"
    cli(binary, "n-1", diamond, "--out", sweep)
    summary = json.loads(cli(binary, "summary", sweep / "result.json"))
    assert summary["comparison_basis"] == "baseline" and summary["status"] == "pass"
    assert len(summary["timeline"]) == 8
    assert all(step["before_snapshot_id"] == "baseline" for step in summary["timeline"])
    assert summary["assertion_failure_scopes"] == {"source_outage": 1, "destination_outage": 1}

    scenario = json.loads(cli(binary, "validate", diamond, "--normalized"))
    assert scenario["events"][0]["id"] == "fail-bd"
    scenario["events"] = scenario["events"][:2] + [
        {**scenario["events"][1], "id": "fail-cd-again", "seq": 5},
    ]
    before = write_json(directory / "before.json", scenario)
    repeated = directory / "repeated"
    cli(binary, "simulate", before, "--out", repeated, code=1)
    summary = json.loads(cli(binary, "summary", repeated / "result.json"))
    noop = summary["timeline"][-1]
    assert noop["event"]["sequence"] == 5
    assert noop["event"]["disposition"] == "noop" and not any(noop["route_counts"].values())
    assert noop["newly_failing_assertions"] == []
    assert summary["newly_failing_assertion_transitions"] == 1
    assert summary["affected_assertions"][0]["failed_snapshots"] == 2

    scenario["events"] = []
    for link in scenario["links"]:
        if link["id"] in {"bd", "cd"}:
            link["initial_state"] = "down"
    scenario["assertions"].append({**scenario["assertions"][0], "id": "new-check"})
    after = write_json(directory / "after.json", scenario)
    delta = json.loads(cli(binary, "compare", before, after, "--scenarios"))
    assert delta["after"]["snapshot_id"] == "baseline"
    assert len(delta["withdrawn_routes"]) == 3
    assert [a["assertion_id"] for a in delta["newly_failing_assertions"]] == ["a-to-d"]
    assert delta["other_assertion_changes"] == [{"assertion_id": "new-check", "before": "absent", "after": "fail"}]
    delta = json.loads(cli(binary, "compare", before, after, "--scenarios", "--from", "event-2"))
    assert delta["newly_failing_assertions"] == [] and not any(delta["route_counts"].values())
    baseline_only = directory / "baseline-only"
    cli(binary, "simulate", after, "--out", baseline_only, code=1)
    summary = json.loads(cli(binary, "summary", baseline_only / "result.json"))
    assert summary["timeline"] == [] and summary["newly_failing_assertion_transitions"] == 0
    assert all(issue["first_failure_snapshot_id"] == "baseline" for issue in summary["affected_assertions"])

    parallel = json.loads(cli(binary, "validate", diamond, "--normalized"))
    parallel["events"] = []
    primary = next(link for link in parallel["links"] if link["id"] == "bd")
    alternate = {**primary, "id": "bd-alt", "initial_state": "down"}
    parallel["links"].append(alternate)
    write_json(before, parallel)
    primary["initial_state"], alternate["initial_state"] = "down", "up"
    write_json(after, parallel)
    delta = json.loads(cli(binary, "compare", before, after, "--scenarios"))
    swap, = delta["ecmp_changes"]
    assert swap["router"] == "b" and swap["before_count"] == swap["after_count"] == 1
    assert swap["removed"] == [{"neighbor": "d", "link": "bd", "interface": "bd@b"}]
    assert swap["added"] == [{"neighbor": "d", "link": "bd-alt", "interface": "bd-alt@b"}]
    assert delta["metric_changes"] == []
    assert not cli(binary, "compare", result, result, "--to", "unknown", code=2)

    document = json.loads(result.read_text())
    check_result_validation(binary, diamond, result, sweep / "result.json", directory)
    for completed in (0, 3):
        partial = {**document, "status": "incomplete", "incomplete_reason": "test budget reached",
                   "completed_snapshots": completed, "requested_snapshots": len(document["snapshots"]),
                   "snapshots": document["snapshots"][:completed], "events": document["events"][:max(0, completed - 1)],
                   "assertions": json.loads(json.dumps(document["assertions"][:completed]))}
        rehash(partial)
        path = write_json(directory / "partial.json", partial)
        summary = json.loads(cli(binary, "summary", path, code=3))
        assert summary["completed_snapshots"] == completed and summary["requested_snapshots"] == 6
        assert len(summary["timeline"]) == max(0, completed - 1)
        if completed:
            delta = json.loads(cli(binary, "compare", result, path, "--to", "event-2", code=3))
            assert delta["after"]["incomplete_reason"] == "test budget reached"
        assert not cli(binary, "compare", result, path, "--to", "event-5", code=3)

    bad = write_json(directory / "tampered.json", {**document, "scenario_name": "tampered"})
    assert not cli(binary, "summary", bad, code=2)
    assert not cli(binary, "compare", result, bad, code=2)


def check_result_validation(binary, diamond, replay, sweep, directory):
    path = directory / "supplied.json"

    def reject():
        for args in [("explain", path, "--assertion", "a-to-d"), ("summary", path), ("compare", replay, path),
                     ("explain", path, "--first"), ("summary", path, "--human")]:
            assert not cli(binary, *args, code=2)

    def malformed(original, mutate):
        document = copy.deepcopy(original)
        mutate(document)
        rehash(document)
        write_json(path, document)
        reject()

    # Complete runs can supply either or both counts, including the baseline.
    for saved in (replay, sweep):
        original = json.loads(saved.read_text())
        size = len(original["snapshots"])
        for counts in ({"requested_snapshots": size}, {"completed_snapshots": size},
                       {"requested_snapshots": size, "completed_snapshots": size}):
            doc = copy.deepcopy(original)
            doc.update(counts)
            rehash(doc)
            write_json(path, doc)
            summary = json.loads(cli(binary, "summary", path))
            assert summary["completed_snapshots"] == summary["requested_snapshots"] == size
            assert f"{size}/{size} snapshots" in cli(binary, "summary", path, "--human")

        for key in ("requested_snapshots", "completed_snapshots"):
            for value in (0, size + 1, float(size), str(size), True):
                malformed(original, lambda d: d.update({key: value}))
        malformed(original, lambda d: d.update(incomplete_reason="stopped early"))

    for suffix in (b"\0", b" \n\0{}", b"{}", b"\xff"):
        path.write_bytes(replay.read_bytes() + suffix)
        reject()

    # A parser keeping only the last occurrence would see the original
    # digest-valid document. Check decoded keys within a nested object too.
    raw = replay.read_bytes()
    for key, duplicate in [(b'"schema_version":', b'"schema_version":0,'),
                           (b'"assertion_id":', br'"assertion_\u0069d":null,')]:
        assert key in raw
        path.write_bytes(raw.replace(key, duplicate + key, 1))
        reject()

    # Preserve the root-zero depth boundary for scalars, keys and containers.
    # Extra fields participate in the digest even when reports ignore them.
    for leaf, levels in ((0, 127), ({}, 127), ([], 127), ({"key": True}, 126)):
        nested = copy.deepcopy(leaf)
        for _ in range(levels):
            nested = [nested]
        doc = json.loads(raw)
        doc["extra"] = nested
        rehash(doc)
        write_json(path, doc)
        assert json.loads(cli(binary, "summary", path))["status"] == "fail"
        doc["extra"] = [nested]
        rehash(doc)
        write_json(path, doc)
        reject()

    def reorder(doc):
        # Keep event/snapshot references intact while putting the pairs out of order.
        events, snapshots = doc["events"], doc["snapshots"]
        events[1], events[3] = events[3], events[1]
        snapshots[2], snapshots[4] = snapshots[4], snapshots[2]

    def duplicate_id(doc):
        doc["events"][1]["id"] = doc["snapshots"][2]["event_id"] = doc["events"][0]["id"]
        doc["assertions"][2]["findings"][0]["event_id"] = doc["events"][0]["id"]

    document = json.loads(replay.read_text())
    for mutate in (
        reorder, duplicate_id,
        lambda d: d["events"].pop(),
        lambda d: d["events"][0].update(id="wrong"),
        lambda d: d["events"][0].update(snapshot_sha256="0" * 64),
        lambda d: d["events"][0].update(disposition="noop"),
        lambda d: d["events"][0].update(type="router_down"),
        lambda d: d["events"][1].update(at_ns=0),
        lambda d: d["snapshots"][0].update(sequence=1),
        lambda d: d["snapshots"][1].update(sequence=2),
        lambda d: d["assertions"].append(copy.deepcopy(d["assertions"][0])),
        lambda d: d.update(assertions=[r for r in d["assertions"] if r["status"] == "pass"], status="pass"),
    ):
        malformed(document, mutate)

    for mutate in (
        lambda f: f.update(path=[]),
        lambda f: f.update(destination="10.10.4.2"),
        lambda f: f["path"][0].update(router="b"),
        lambda f: f["path"][0]["next_hop"].update(action="loop"),
        lambda f: f["path"][0]["route_decision"].update(kind="ospf", metric=3),
        lambda f: f.update(cycle_entry=0),
        lambda f: f.update(reachable_component=["b"]),
        lambda f: f.update(reachable_component=["a", "c", "b", "a"]),
        lambda f: f.update(unreachable_origin="b"),
        lambda f: f["frontier"][0].update(state="endpoint_unavailable"),
    ):
        malformed(document, lambda d: mutate(d["assertions"][2]["findings"][0]))

    def swap_targets(doc, index):
        first, second = (case["failure"] for case in doc["resilience"]["cases"][index:index + 2])
        first["target"], second["target"] = second["target"], first["target"]

    def change_state(doc, index, field, replacement=None):
        # Recompute every affected digest, including the physical snapshot.
        snapshot = doc["snapshots"][index]
        if replacement is None:
            snapshot[field].pop()
        else:
            snapshot[field] = replacement
        physical = {k: snapshot[k] for k in ("available_routers", "administratively_up_links", "routes")}
        data = json.dumps(physical, sort_keys=True, separators=(",", ":")).encode()
        snapshot["sha256"] = hashlib.sha256(data).hexdigest()
        if index:
            doc["events"][index - 1]["snapshot_sha256"] = snapshot["sha256"]
        for record in doc["assertions"]:
            if record["snapshot_id"] == snapshot["id"]:
                record["snapshot_sha256"] = snapshot["sha256"]
                for finding in record["findings"]:
                    finding["snapshot_sha256"] = snapshot["sha256"]

    # The last snapshot passes and is never visited by the first failure's
    # witness. Keep both the route and next-hop counts unchanged.
    assert document["assertions"][-1]["status"] == "pass"
    duplicate = copy.deepcopy(document["snapshots"][-1]["routes"])
    duplicate[2] = duplicate[0]
    malformed(document, lambda d: change_state(d, 5, "routes", duplicate))

    # A supplied forwarding table may have a cycle even though converged SPF
    # cannot produce one. Check the actual a -> c -> a edges and repeated vertex.
    loop = copy.deepcopy(document)
    snapshot = loop["snapshots"][1]
    routes = copy.deepcopy(snapshot["routes"])
    routes[2]["next_hops"] = [{"neighbor": "a", "link": "ac", "interface": "ac@c"}]
    steps = [{"router": r["router"], "route_decision": {"kind": r["kind"], "metric": r["metric"]},
              "next_hop": copy.deepcopy(r["next_hops"][0])} for r in (routes[0], routes[2], routes[0])]
    steps[-1]["next_hop"] = {"action": "loop"}
    finding = copy.deepcopy(loop["assertions"][4]["findings"][0])
    finding.update(kind="loop", terminal_reason="loop", cycle_entry=0, path=steps,
                   sequence=1, event_id=snapshot["event_id"], message="Universal ECMP delivery failed: loop")
    loop["assertions"][1].update(status="fail", findings=[finding])
    change_state(loop, 1, "routes", routes)
    rehash(loop)
    write_json(path, loop)
    assert "cycle enters at step 0" in cli(binary, "explain", path, "--assertion", "a-to-d", code=1)
    assert "a via ac@a c via ac@c a (loop)" in cli(binary, "explain", path, "--first", code=1)
    # Index by key without changing array order in the hashed document.
    reordered = copy.deepcopy(loop)
    change_state(reordered, 1, "routes", routes[::-1])
    rehash(reordered)
    write_json(path, reordered)
    assert "cycle enters at step 0" in cli(binary, "explain", path, "--assertion", "a-to-d", code=1)
    assert json.loads(cli(binary, "summary", path))["status"] == "fail"
    assert json.loads(cli(binary, "compare", replay, path, "--to", "event-1"))["ecmp_changes"]
    # Keep event counts unchanged while duplicating a nonadjacent route key.
    duplicate = copy.deepcopy(routes)
    duplicate[2]["router"] = duplicate[0]["router"]
    malformed(loop, lambda d: change_state(d, 1, "routes", duplicate))
    for mutate in (
        lambda f: f.update(cycle_entry=1),
        lambda f: f.pop("cycle_entry"),
        lambda f: f["path"][0]["next_hop"].update(interface="wrong"),
        lambda f: f["path"][0]["next_hop"].update(extra="ignored"),
        lambda f: f["path"][1].update(router="b"),
        lambda f: f["path"].pop(),
    ):
        malformed(loop, lambda d: mutate(d["assertions"][1]["findings"][0]))

    document = json.loads(sweep.read_text())
    # An invalid outgoing interface gives an incomplete evaluation, even
    # though v1 groups it with failures of the same scope. Keep the other
    # endpoint outages and the route widths intact.
    for index in (0, 1):
        partial = copy.deepcopy(document)
        partial.update(status="incomplete", incomplete_reason="incomplete reachability analysis",
                       completed_snapshots=9, requested_snapshots=9)
        snapshot = partial["snapshots"][index]
        route = snapshot["routes"][0]
        hop = route["next_hops"][0]
        hop["interface"] = "invalid"
        finding = copy.deepcopy(partial["assertions"][5]["findings"][0])
        finding.update(kind="incomplete", terminal_reason="incomplete", message="invalid interface",
                       sequence=snapshot["sequence"], event_id=snapshot["event_id"],
                       path=[{"router": "a", "route_decision": {"kind": route["kind"], "metric": route["metric"]},
                              "next_hop": hop}])
        partial["assertions"][index].update(status="incomplete", findings=[finding],
                                            failure_scope="network" if index else "baseline")
        plan = partial["resilience"]
        failures = plan["cases"][0]["failed_requirements"] if index else plan["baseline_failed_requirements"]
        failures.append("a-to-d")
        change_state(partial, index, "routes", snapshot["routes"])
        rehash(partial)
        write_json(path, partial)
        assert json.loads(cli(binary, "summary", path, code=3))["assertion_evaluations"]["incomplete"] == 1
        for cmd, flag in [("summary", "--human"), ("explain", "--first")]:
            report = cli(binary, cmd, path, flag, code=3)
            assert "Baseline failures 0  Network failures 0  Endpoint outages 2 (excluded)" in report
            assert "Incomplete evaluations 1" in report and "First incomplete check" in report

    for mutate in (
        lambda d: swap_targets(d, 0),
        lambda d: swap_targets(d, 5),
        lambda d: change_state(d, 1, "administratively_up_links", ["ab", "bd", "cd"]),
        lambda d: change_state(d, 6, "available_routers", ["a", "b", "d"]),
        lambda d: change_state(d, 1, "available_routers"),
        lambda d: change_state(d, 6, "administratively_up_links"),
        lambda d: change_state(d, 1, "administratively_up_links"),
        lambda d: d["resilience"]["cases"][0]["failed_requirements"].append("a-to-d"),
        lambda d: d["resilience"]["cases"][0]["preexisting_failures"].append("a-to-d"),
        lambda d: d["resilience"]["cases"][4]["endpoint_outages"].clear(),
        lambda d: d["resilience"]["cases"][4]["endpoint_outages"][0].update(kind="destination_outage"),
        lambda d: d["resilience"]["cases"][4]["endpoint_outages"].append(
            {"kind": "source_outage", "assertion_id": "a-to-d"}),
        lambda d: d["assertions"][5]["findings"][0].update(source="b"),
        lambda d: d["events"][0].update(at_ns=1),
        lambda d: d["resilience"]["excluded_components"].append(
            {"kind": "router", "target": "a", "reason": "already_down"}),
    ):
        malformed(document, mutate)

    # One unavailable source, two excluded links, and a surviving requirement
    # that fails when either remaining link goes down.
    degraded = json.loads(cli(binary, "validate", diamond, "--normalized"))
    degraded["routers"][1]["initial_state"] = "down"
    degraded["assertions"].append({**degraded["assertions"][0], "id": "b-to-d", "source": "b"})
    source = write_json(directory / "degraded.json", degraded)
    cli(binary, "n-1", source, "--out", directory / "degraded", code=1)
    saved = directory / "degraded/result.json"
    failures = json.loads(saved.read_text())
    # Input order need not match the lexical order of a report.
    reordered = copy.deepcopy(failures)
    reordered["assertions"].reverse()
    rehash(reordered)
    write_json(path, reordered)
    assert not json.loads(cli(binary, "compare", saved, path))["other_assertion_changes"]
    for file in (saved, path):
        summary = json.loads(cli(binary, "summary", file))
        assert [issue["assertion_id"] for issue in summary["affected_assertions"]] == ["a-to-d", "b-to-d"]
    first = failures["resilience"]["cases"][0]
    assert first["failed_requirements"] == ["a-to-d"] and first["preexisting_failures"] == ["b-to-d"]
    overview = cli(binary, "summary", saved, "--human")
    assert "baseline failure b-to-d" in overview and "preexisting failure b-to-d" in overview
    assert "network failure a-to-d" in overview
    assert overview == cli(binary, "summary", path, "--human")
    assert "network" in cli(binary, "explain", saved, "--assertion", "a-to-d", code=1)
    assert json.loads(cli(binary, "summary", saved))["status"] == "fail"
    for key in ("failed_requirements", "preexisting_failures"):
        malformed(failures, lambda d: d["resilience"]["cases"][0][key].clear())
    malformed(failures, lambda d: d["resilience"]["baseline_failed_requirements"].clear())
    malformed(failures, lambda d: d["resilience"]["excluded_components"].clear())

    for completed in (0, 1, 6):
        partial = copy.deepcopy(document)
        cases = max(0, completed - 1)
        partial.update(status="incomplete", incomplete_reason="test budget reached",
                       completed_snapshots=completed, requested_snapshots=len(document["snapshots"]))
        del partial["snapshots"][completed:], partial["assertions"][completed:], partial["events"][cases:]
        del partial["resilience"]["cases"][cases:]
        partial["resilience"]["completed_cases"] = cases
        rehash(partial)
        write_json(path, partial)
        assert len(json.loads(cli(binary, "summary", path, code=3))["timeline"]) == cases
        assert "test budget reached" in cli(binary, "explain", path, "--assertion", "a-to-d", code=3)
        for command, option in [("explain", "--first"), ("summary", "--human")]:
            overview = cli(binary, command, path, option, code=3)
            assert f"incomplete  {completed}/9 snapshots" in overview and "test budget reached" in overview
            assert ("Requirements unknown" in overview) == (completed == 0)
        comparison = cli(binary, "compare", replay, path, code=3)
        assert bool(comparison) == bool(completed)
        if cases:
            malformed(partial, lambda d: swap_targets(d, 0))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temporary:
        run(sys.argv[1], Path(sys.argv[2]), Path(temporary))
