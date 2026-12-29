# RouteProof model contract

**Model ID:** `ospf_spf_v1`

**Scenario schema:** `schemas/scenario-v1.schema.json` (version 1)

**Result schema:** `schemas/result-v1.schema.json` (version 1)

**Status:** frozen, implemented and accepted v0.1 contract. Input validation, physical topology, SPF, converged replay, universal reachability and validated witnesses pass independent checks. Two fresh Linux FRR matrices reproduce all 27 snapshots and 687 slots; native timing/scaling and authoritative Linux small-workload RSS are published ([acceptance](../evidence/linux/README.md)).

This document defines the behavior the engine must implement. The JSON Schemas define the structural data contract for YAML or JSON inputs and canonical JSON results. Semantic checks below remain mandatory even when a document passes schema validation.

## Supported model

- One IPv4 OSPF-style area, area 0. The model is a converged SPF calculation, not an OSPF daemon or wire-protocol implementation.
- Routers have stable IDs and unique 32-bit IPv4-form OSPF router IDs. Router IDs are compared numerically.
- Links are numbered point-to-point physical links with unique stable IDs. Endpoints must be distinct known routers. Parallel links are allowed.
- A link supplies positive directional costs `cost_ab` and `cost_ba`, each in `1..65535`. The outgoing interface identity is derived as `<link-id>@<router-id>`. This simulator identity is stable and does not claim to be a Linux or vendor interface name.
- Routers and links start `up` unless `initial_state` is `down`. Router availability and link administrative state are separate.
- Prefixes are non-overlapping IPv4 networks with lengths in `1..32`, exactly one known origin, and a stub cost in `1..65535`. Prefix text must name its canonical network address. Default routes (`/0`) are unsupported.
- A prefix origin delivers locally through a connected terminal action. A remote route has metric `distance(source, origin) + stub_cost`. Connected metadata is kept distinct from the OSPF calculation metric when comparing FRR output.
- A destination address must match exactly one declared prefix. There is no longest-prefix-match tie or overlap behavior in v0.1.
- At least one router and one prefix are required. Links, events, and reachability assertions may be empty. A `must_reach` assertion has `quantifier: all` and `scope: every_snapshot`.

## Forwarding calculation

The loader assigns prefix indices in ascending numeric network address order. Each origin's `prefixes_by_origin` list and each router's forwarding table preserve that order. Assertion resolution and address lookup both binary-search the disjoint prefixes. Library callers constructing a `Scenario` directly must supply prefixes in the same numeric order. The serializer orders route rows by router ID and prefix text.

Use a directed graph internally. An arc from router `x` to `y` uses the directional cost of `x`'s outgoing interface. Both directions of a physical link are usable only while the link is administratively up and both endpoint routers are available.

Source SPF runs Dijkstra from each available source and propagates first-hop sets over the shortest-path DAG. Origin SPF runs Dijkstra over reversed arcs from each active prefix origin. An outgoing interface is a first hop exactly when its forward cost plus the neighbor's distance equals the source's distance. Both calculations preserve parallel interfaces, sort next hops by `(neighbor, link, interface)`, and omit unreachable prefixes.

The per-source scratch limit applies in both modes, including to routers without prefixes. With `A` available routers and `D` operational outgoing interfaces at a source, at most `D × (A − 1)` first-hop references can propagate from that source. Each usable parallel interface counts separately. When this bound exceeds the limit, RouteProof checks actual usage for that source with source SPF before routing by origin. It chooses source SPF for the whole snapshot if the checks plus active origins would require at least `A` traversals.

Exact checks run in source order and count the routes and logical next-hop references required by the checked sources. If those sources alone exceed either forwarding budget, routing stops immediately. Skipped sources cannot exhaust scratch. If a check exhausts scratch, RouteProof falls back to source SPF to determine whether an earlier skipped source exceeded a forwarding budget first.

For the FRR-compatible profile, validate this conservative bound before calculation:

```text
(R - 1) * maximum_directional_cost + maximum_stub_cost < 0x00ffffff
```

Check integer arithmetic before multiplication and addition. This keeps all allowed simple-path costs below OSPF infinity. Router IDs, IDs, timestamps, event sequence numbers, route counts, and intermediate route costs also require explicit range and overflow checks.

With strictly positive link costs, every selected forwarding edge must strictly reduce distance to the route origin. Treat this as a runtime invariant. Full recomputation is the initial algorithm; do not retain all-pairs path lists or add incremental SPF before profiling shows a need.

## Baseline routing interface

`routeproof routes FILE [--timing]` computes the declared initial state only. Its diagnostic JSON format is [baseline-v1.schema.json](../schemas/baseline-v1.schema.json), separate from the simulation result. It does not apply events or evaluate assertions. Route rows are ordered lexically by `(router, prefix)`; first-hop sets by `(neighbor, link, interface)`. A remote route records `distance_to_origin`, `metric = distance + stub_cost`, and equal `protocol_cost`. Connected delivery has distance and metric 0, protocol cost equal to stub cost, and an empty next-hop set. Prefix lookup uses the validated disjoint attachment domain.

The library accepts a `spf::PhysicalState` separately from immutable topology and recomputes all tables. State dimensions are checked before routing. Unavailable sources retain empty tables. Dijkstra scratch storage is reused, and prefixes sharing a source/origin share immutable next-hop sets. Runtime validation checks every selected interface's availability, shortest-path equality, and strictly decreasing distance to its origin. The library stores no all-pairs trees or complete paths. Replay reuses the current tables and serialized route rows for exact physical-state no-ops. Each no-op has its own snapshot and evaluates every assertion within the same output and analysis budgets.

`forwarding::RoutingLimits` defaults to 1,000,000 materialized route entries, 4,000,000 logical next-hop references (including references from prefixes sharing a set), and 4,000,000 per-source scratch next hops. Counters are checked before insertion. Limit exhaustion raises `spf::ResourceLimit`; the CLI exits 3 with a diagnostic and emits no partial route output. Library callers may override these operational limits. State dimensions must match the topology. The routing library requires the validated positive-cost model from the input module.

`--timing` writes separate stderr JSON with a monotonic `baseline_compute_ns` sample. It includes SPF, ECMP propagation, table construction, and runtime invariant validation; it excludes input parsing, state initialization, and output serialization. No canonical JSON field varies with this measurement. This is a timing hook, not published performance evidence.

`routeproof routes FILE --from ROUTER --to IPv4` explains one baseline lookup
in plain text. Supply the source router ID and a canonical IPv4 address in a
declared prefix. Invalid selectors exit 2. A completed lookup exits 0 even if
the source or origin is down or the route is absent.

The lookup uses the same routing limits as a full baseline. It computes
routes only to the selected origin when conservative bounds guarantee
that the entire baseline fits. With R routers, P prefixes and L links,
those bounds are R × P route entries, 2 × L × P next-hop references and
D × (R − 1) scratch references per source with D outgoing interfaces.
The bounds count even unavailable routers and down links. If any bound
exceeds its limit, RouteProof computes the full baseline. Actual exhaustion
at any source or origin still exits 3.

For a remote destination the report lists outgoing interfaces individually.
It marks the installed next hops and shows the outgoing cost plus the
neighbor's distance to the origin, before the stub cost. The reverse cost
is informational. A higher-cost neighbor may itself route back through the
source. Only selected interfaces satisfy the shortest-path rule. Use a
failure sweep to determine which alternatives work after reconvergence.

## Input validation and unsupported constructs

Reject duplicate YAML/JSON keys, multiple YAML documents, custom YAML tags, unknown fields, duplicate IDs, duplicate router IDs, unresolved endpoints/origins/event targets, self-links, noncanonical or invalid addresses, default routes, overlapping prefixes, and event-order violations. Recognized explicit YAML tags are `map`, `seq`, `str`, `int`, `bool`, `float`, and `null` in the standard YAML namespace; their node kinds and the expected field types must agree. Mapping keys must be strings. Diagnostics identify the field or source location, offending value, and expected rule. No accepted input may silently discard a field that could affect routing.

Files ending in `.json` (case insensitive) use strict JSON syntax. Raw NUL bytes are invalid anywhere in JSON input, including after the document. An escaped `\u0000` inside a string remains valid JSON. JSON object/array input is also recognized by content when the source has another name. Flow-style YAML remains supported, including UTF-16LE and UTF-32LE without a byte order mark. JSON Unicode escapes, including valid surrogate pairs, decode to the same UTF-8 values as literal text. Duplicate keys are checked after escape decoding, before normalization. YAML aliases may refer to completed nodes; aliases to an active ancestor are rejected as recursive.

Input parsing has operational budgets: 16 MiB of source bytes, 1,000,000 node/alias occurrences (including mapping keys), 100,000 entries per mapping or sequence, 64 KiB per decoded scalar, and syntactic nesting depth 128 (root depth 0). File reads stop at the byte budget; the remaining budgets are enforced while parsing, before topology construction. Exceeding a budget is an input error (CLI exit 2). Library callers can supply `InputLimits` to `load_scenario` or `parse_scenario`. These limits bound processing resources without changing normalized scenario semantics.

CLI summaries and diagnostics escape terminal controls and malformed UTF-8 bytes. Normalized JSON retains the original validated string values and hashes.

| Supported in v0.1 | Explicitly unsupported in v0.1 |
| --- | --- |
| One area (area 0), IPv4, single-origin disjoint prefixes | Multiple areas, IPv6, VRFs, overlapping prefixes, multiple origins |
| Numbered point-to-point links, asymmetric positive costs, parallel links | Broadcast networks, DR elections, tunnels |
| Connected origin attachments and remote OSPF-style routes | External/redistributed/default routes, dynamic prefix announcements, policy changes |
| Link/router availability failures and restoration | Cost-change events, BFD, packet/adjacency state machines, LSA aging/flooding |
| Converged snapshots and all-branch `must_reach` checks | Transient forwarding, detection delay, router-by-router installation |
| Strict versioned YAML/JSON data model | Full FRR configuration import |

Unsupported values and fields are errors, not ignored extensions.

## Events, snapshots, and reachability

Events are `link_down`, `link_up`, `router_down`, or `router_up`. Each has a unique ID, unique positive sequence number, and nonnegative `at_ns`. Sequence number defines execution order; timestamps must be nondecreasing in sequence order and are annotations only. Equal-time events are each applied and checked separately. Declaration order does not change event order.

An event targeting an already matching state is a recorded no-op. Unknown targets are errors. Router restoration preserves each incident link's administrative state. Start with a fully converged baseline, then apply each event, recompute every route table, publish one atomic converged snapshot, evaluate assertions, and save the result. No check sees partial or stale forwarding state.

For `must_reach` with quantifier `all`, every eligible ECMP choice at each hop must eventually deliver to the requested attachment. Check the whole reachable forwarding graph, including cycles; do not enumerate every simple path. Reject an assertion if the source or attachment is down, any eligible branch lacks a usable action, or any reachable cycle can persist. A successful branch never cancels a failed branch.

Findings distinguish `source_down`, `destination_down`, `no_route`, `link_down`, `next_hop_down`, `loop`, and `incomplete`. A missing route after a partition is a failed assertion with available-component/frontier evidence, not automatically an SPF defect. An incomplete analysis never counts as a pass. Witness paths and partition evidence must be checked against their referenced snapshot.

### Automatic single-failure testing (N−1)

`routeproof n-1 FILE --out DIR` computes the initial baseline, then independently
fails each operational physical link and each available router. Every candidate
copies the same baseline state, preserving all initial unavailability. Link
failures disable both directional arcs; router failures leave link administration
unchanged. Authored events are validated as usual but never applied in this mode;
an empty `events` array is sufficient. Cases run in normalized link order followed
by normalized router order, with generated IDs `n-1-1`, `n-1-2`, etc. and zero
annotation timestamps. Initially down links/routers and links with unavailable
endpoints are listed in `resilience.excluded_components`, with their reasons.

The canonical result has `analysis_mode: "n-1"` and a `resilience` section. Every
requirement is evaluated on the baseline and every failure using the existing
universal ECMP checker and validated witnesses. Its `failure_scope` is `none`,
`baseline`, `network`, `source_outage`, or `destination_outage`. A generated router
failure at the requirement's source or destination origin is an endpoint outage;
source-down retains precedence if both endpoints are unavailable. Failures
already present at baseline are identified separately. Each case lists
`failed_requirements`, `preexisting_failures`, and `endpoint_outages`, and references
its full routing snapshot.

The run exits 0 when the baseline and every requirement with surviving endpoints
pass, 1 for baseline or network requirement failures, 2 for invalid input/arguments,
and 3 for incomplete coverage or output failure. Endpoint outages retain failed
assertion records and witnesses but do not fail the run's network resilience
status. Redundancy reductions alone do not fail reachability requirements. With
no assertions, status describes a vacuously passing requirement set; route impacts
are still reported. `explain` supports these results and displays each scope.

`resilience.cases[].redundancy_reductions` compares every baseline route's ECMP
first-hop count with its recomputed count under that failure, including routes
without assertions. Each entry gives source, prefix, origin, before/after counts,
reachability, and `redundancy_lost` when the count drops below two. A change from
three to two choices is a reduction that retains redundancy; two to one loses
redundancy while retaining reachability; two to zero also loses the route.
`unreachable_routes` lists all baseline routes lost between surviving endpoints,
including routes with only one baseline next hop. Endpoint outages are excluded
from both route-impact lists. This is explicitly `ecmp_first_hops` redundancy:
parallel interfaces count separately, unequal-cost backup paths are not counted,
and multiple first hops do not certify link- or router-disjoint end-to-end paths.

`engine::single_failures` retains only the baseline and one candidate; the output
consumer atomically publishes each case with its snapshot and complete assertion
set. The normal simulation limits cover the baseline plus the generated cases,
not the ignored event count. Resource-limit or caught computation failures return
`incomplete`, retain only completed cases, and record requested/completed coverage
in `resilience` and the normal snapshot coverage fields. Artifacts are written
after the sweep returns; Ctrl-C or process termination does not save partial
results. Canonical hashes include mode and resilience data; `events_sha256`
still hashes the original normalized authored events, whose
ignored count is explicit. `run.json` records the mode alongside normal provenance.

### Implemented replay and analysis interfaces

`engine::replay` retains a current snapshot and computes a candidate's complete tables before publishing through its observer. A routing failure never publishes partially computed tables. The output consumer publishes each snapshot and its full assertion set together. Router events mutate only router availability, and link events mutate only link administrative state. Identical states have identical snapshot hashes, including no-ops; snapshot/event identities remain separate.

`analysis::DestinationAnalysis` builds a graph once per requested destination prefix and snapshot. It validates every selected link and interface against physical state. An iterative traversal starts at the delivery action and marks a router safe once every one of its next-hop interfaces leads to a safe router. Failed branches and cycles keep their sources unsafe, even when a cycle has a delivery exit. Passing sources need no path enumeration. For a failed source, the checker follows the first unusable edge or unsafe successor in canonical order until it reaches a terminal or repeats a vertex. A cycle witness includes the repeated vertex and zero-based `cycle_entry`. Source-down takes precedence when both source and origin are unavailable. A connected action is terminal only at the available origin. Malformed interfaces and terminal actions are `incomplete`.

Every emitted witness is checked again for route membership, physical traversal, terminal state, and cycle closure by `validate_witness`. No-route certificates contain the exact available component at the current drop router, every boundary link and its unavailable state, and unavailable routers at that boundary. A malformed FIB may omit a route even inside a physically connected component; the checker does not claim a physical partition in that case. Historical paths are not retained. The independent Python replay reference revalidates all emitted paths/frontiers and compares every snapshot's full route domain against Floyd–Warshall.

Graph classification takes `O(R + H)` time/storage per destination, where `H` is that destination's forwarding-edge count; witness selection is bounded by `R + 1` steps. All traversals are iterative. A physical certificate takes `O(R + L)` work. Graphs are cached per destination within the current snapshot, then released. Canonical JSON history is retained within explicit output budgets; C++ snapshots retain no unbounded history.

`output::SimulationLimits` defaults to 10,000 snapshots (including baseline), 1,000,000 assertion evaluations, 100,000 destination analyses, 10,000,000 cumulative analyzed vertices, 40,000,000 conservatively charged analyzed edges, 2,000,000 retained route rows, 8,000,000 retained next-hop references, and a conservative 64 MiB canonical-output allowance including digest/structure overhead. Edge charging counts the snapshot's total logical next-hop references for each destination analysis, so it may reject earlier than an exact per-destination count. `AnalysisLimits` additionally caps each graph at 1,000,000 vertices and 4,000,000 edges. Routing limits remain those documented above. Library callers may override limits; these counters bound retained work/data, not process RSS. One candidate table/serialization may coexist with completed output.

The v1 output budget charges the initial result with empty history arrays plus
512 bytes. Each snapshot costs its full encoded size plus 256 bytes, even on a
no-op. Each assertion costs its encoded size before inserting the result digest,
plus 128 bytes for the record and 128 per finding. N−1 also charges the baseline
failure list and each encoded case, with 128 extra bytes per case. Finally, each
snapshot incurs the encoded event size, including four bytes for the baseline
`null`. These allowances make the cutoff reproducible even when the final file
is smaller than the budget.

The writer keeps the encoded assertion and snapshot arrays through the last
completed snapshot. It hashes those bytes and inserts the result digest at the
recorded positions in each finding. An interrupted candidate contributes no
records, summary counts or benchmark samples.

Limit exhaustion or computation failure returns canonical `status: incomplete`, an `incomplete_reason`, and completed/requested snapshot counts. Only fully analyzed snapshots are retained, so a previously passing prefix of a trace never becomes a passing incomplete run. A preflight failure may retain zero snapshots. A small diagnostic result is emitted even when the output allowance is zero. `simulate` returns 3 in these cases. Invalid scenarios return 2 before output creation. Output failures return 3; no successful result is claimed for an unwritten artifact.

`run.json` records compiler/program/model versions, source path, semantic digests, completed snapshots, applied/no-op event counts, and a separate monotonic `simulation_ns`. Its boundary includes replay, route computation, analysis, witness validation, and canonical serialization; it excludes parsing and file writes. No-op events are separately counted and never included in `applied_events`. This diagnostic sample is not published performance or convergence evidence.

### Reading saved results

`explain`, `summary`, and `compare` validate the entire saved result before selecting assertions or snapshots. They limit input to 64 MiB and nesting to 128, reject raw NUL bytes, duplicate JSON keys and unsupported versions, and check result, finding and snapshot hashes. Invalid results exit 2. `explain` escapes terminal controls in displayed strings.

- The baseline has no event. Each later snapshot matches its event in order, ID, sequence, digest and route counts. An applied event changes one component of the specified type and direction. A no-op preserves the previous snapshot digest.
- Each N−1 case removes exactly its named component from the baseline. The retained cases follow the plan implied by the baseline and declared exclusions. The baseline failure list and each case’s network failures, preexisting failures and endpoint outages must match the assertion records.
- Each snapshot has at most one route per router and prefix, even when all assertions pass or none were declared. An N−1 case may retain only baseline router/prefix pairs with the same origin. Routes whose source or origin failed must disappear. For surviving endpoints the reader checks route losses and ECMP reductions, including next-hop counts, reachability and redundancy flags.
- Physical component lists use topology index order. The loader orders IDs lexically, but a topology constructed through the library may use a different order. Readers preserve the saved order for event changes and N−1 cases and reject empty or duplicate IDs.
- All retained snapshots cover the same assertion IDs. Findings must match their assertion, scenario, snapshot and event. The reader checks the path source, route decisions, next hops, terminal action or failed edge, cycle closure and partition evidence against the saved state.
- Assertion statuses agree with their findings. Complete run status follows the assertion outcomes, excluding generated endpoint outages.
- A `pass` or `fail` result includes the baseline and omits `incomplete_reason`. If present, `completed_snapshots` and `requested_snapshots` must each equal the number of saved snapshots, including the baseline. An `incomplete` result requires a nonempty reason and both counts. The completed count matches the saved snapshots and may be zero. The requested count must be positive and at least the completed count.

These checks establish internal consistency. Verifying physical link endpoints and the completeness of a partition frontier requires the original topology, which simulation and the independent reference checks use.

### Diagnosing a run

`routeproof explain RESULT --first` selects the first failed or incomplete
requirement in snapshot order, breaking ties by assertion ID. It skips
excluded N−1 endpoint outages unless those are the only findings. The
command returns the run's exit code, just like `explain RESULT --assertion ID`.
The latter shows the full history for a chosen requirement.

The diagnosis compares the source route at baseline and at the issue. For
replay it also shows the preceding route when different snapshots are
involved. Applied changes name the component that entered or left the saved
physical state. A no-op has no such change, so the report shows its event
ID and type without guessing its target. The observed boundary describes
the recorded component. It does not establish a minimal set of failures.

`routeproof summary RESULT --human` adds a timeline with affected requirement
IDs. Replay shows the route count in each snapshot. Each N−1 case shows
recorded route losses and ECMP reductions between surviving endpoints.
Baseline failures count once, with continued failures marked preexisting.
Network failures and excluded endpoint outages count failed requirement
evaluations across cases. Incomplete evaluations are counted separately,
even when the v1 scope lists include them alongside failures.
The command exits 0 for any complete run and 3 for an incomplete
run. Both text views use the same saved-result checks as the JSON reports.

The declared requirement count comes from the common assertion IDs in the
retained snapshots. If a budget stops the run before baseline, the count is
unknown. With an empty assertion set, `simulate` and `n-1` warn on stderr
and both text views flag the lack of reachability checks.

## Semantic comparisons and run summaries

`routeproof compare BEFORE AFTER [--from ID] [--to ID]` reads two saved results.
Use the same path twice to compare snapshots within one run. Each selector
defaults to `baseline`. Use snapshot IDs such as `event-2`, where the suffix is
the event sequence number. Add `--scenarios` to replay both inputs as YAML or
JSON scenarios and compare their selected snapshots directly.

The comparison matches routes by `(router, prefix)` and reports added and
withdrawn routes separately. For routes present in both snapshots, it reports
before/after metrics and origin or route-kind changes. ECMP changes include
added and removed `(neighbor, link, interface)` tuples and both set sizes. A
replacement at the same width is a change, including a switch between parallel
links or between two single next hops. A surviving route can appear in more
than one category. Route additions and withdrawals have their own categories.

Assertions match by stable ID across inputs. Keep the same ID for the same
requirement across scenarios. The two sides include assertion-set hashes to
identify changes to that set. Newly failing assertions passed in the before
snapshot and failed in the after snapshot. Recoveries move from fail to pass.
Assertion additions, removals, and transitions involving incomplete evaluations
appear separately as status changes.
Failure entries identify the assertion, source, destination, and finding kind.
Use `explain` for the full witness and partition evidence.

`routeproof summary RESULT` reports requested and completed coverage, route
change counts, affected route sources and prefixes, and affected assertions
with their first and last failing snapshot and number of failed or incomplete
evaluations. The timeline compares each authored event with the preceding
snapshot, including no-ops. Each N−1 case compares with the baseline instead,
with its failed component in the timeline and recorded assertion scopes
counted separately. Counts sum the transitions, so a route or assertion can
contribute more than once. Assertion evaluation totals include the baseline.

By default both commands print deterministic JSON with their own `kind` and
`schema_version: 1` and read existing `result.json` files with the same bounded
digest and reference checks as `explain`. They exit 0 for complete source runs,
including runs with failed assertions. They exit 3 for incomplete runs and
report the retained coverage when the requested snapshots are available. If a
snapshot is missing from an incomplete run, `compare` reports that the
comparison could not be completed. Invalid inputs or selectors for complete
runs exit 2. Report write failures exit 3. Report construction is bounded to 64
million route and next-hop references inspected across comparisons. Reports are
generated on demand and require no changes to the canonical result format.

## Deterministic data and hashes

Normalize accepted inputs before hashing: canonical IPv4 and prefix text; routers, links, prefixes, and assertions in their documented stable order; events by sequence; complete next-hop sets sorted by `(neighbor, link, interface)`. Reordering declarations must not alter the normalized scenario or results. Generated workloads must identify the PRNG algorithm as well as the seed.

Canonical result JSON uses UTF-8, ASCII field names and IDs, lexically sorted object keys, no insignificant whitespace, decimal integers, and deterministic array order. `scenario_sha256` hashes the normalized scenario representation. `events_sha256` and `assertions_sha256` hash the corresponding normalized arrays. A snapshot SHA-256 hashes exactly the object containing `available_routers`, `administratively_up_links`, and `routes`, including route metadata. Event identity is excluded so no-ops reuse the same state digest. `canonical_sha256` hashes the canonical result projection after omitting all `canonical_sha256` and `result_sha256` fields; finding records then repeat that result digest without a self-reference. Hashes use SHA-256.

`result.json` contains routing semantics only. Host details, timestamps of the run, wall-clock samples, filesystem paths, and resource usage belong in separate `run.json` provenance. Every failed/incomplete finding includes a reproduction argument vector using a stable `<scenario>` placeholder rather than a machine-specific path.

## Model and schema versioning

The CLI reports project version `0.1.0`, model ID `ospf_spf_v1`, scenario schema version `1`, and result schema version `1`. The optional `analysis_mode: "n-1"` discriminator extends result v1 with resilience data and endpoint-aware aggregation; authored replay documents retain their original fields, hashes, and meaning. A semantic or structural change that would make an existing v1 document mean something different requires a new model/schema version. The five implementation deliverables and their evidence gates are tracked in [acceptance.md](acceptance.md).
