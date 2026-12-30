# Compact N−1 evidence, draft 1

**Proposal for review.** The production CLI still writes full [v1 results](model.md#automatic-single-failure-testing-n1).
The draft schema and offline experiment live in [tools/bench/compact_n1](../tools/bench/compact_n1/).
They do not add a CLI flag or change which files the saved-result readers accept.

## Decision

Keep one full baseline. For each independent outage, save every route that
changed or disappeared relative to that baseline. Keep every assertion outcome,
including passes, every validated failure witness and all route impacts. A reader
can recover any completed snapshot without rerunning SPF or reading earlier
cases. An operator can still examine a route that has no associated assertion.

On the frozen 64-router ring, full v1 stopped after 75 of 128 failures. The
draft encoded **all 128 in 28,280,491 bytes**. Expanding that document reproduced
the complete 111,437,319-byte reference exactly. The complete verdict was
**fail**. Losing link `l0000-0001` or router `r0001` broke requirement
`a000000`. Losing `r0000` or `r0063` took an endpoint offline.

A future opt-in `routeproof n-1 FILE --out DIR --compact` would write
`n-1-compact.json` and a separate `run.json` identifying the format, version,
scenario and document digest. Reserve both names exclusively in a fresh output
directory. Never switch formats on budget exhaustion. Leave `simulate`, ordinary
`n-1`, their libraries, manifests, hashes, limits and consumers unchanged. This
proposal needs separate approval before production implementation.

## Evidence contract

The [draft JSON Schema](../tools/bench/compact_n1/draft-v1.schema.json) uses
`kind = n-1-compact`, `compact_version = 1` and model `ospf_spf_v1`. Require all
three. Reject unknown versions and fields. There is no result `schema_version`
or `snapshots` array. Resolve the schema's `urn:routeproof:result:1` references
locally against [result v1](../schemas/result-v1.schema.json). These reuse
record shapes. The rules below also apply.

| Evidence | Meaning |
| --- | --- |
| Scenario name and scenario, events and assertions hashes | Same normalized input as v1, including validated but ignored authored events. The original scenario is needed for independent replay. |
| `plan` | Every requested failure in normalized order, operational links then available routers. Each entry names a kind and target. The untested suffix remains visible. |
| `assertion_ids` | Every declared requirement in normalized order, even if the baseline was never published. An empty list means zero requirements. |
| `baseline` | Full v1 baseline snapshot, including all available routers, administratively up links, routes and state digest. Null only when no snapshot was published. |
| `events`, `deltas`, `resilience.cases` | Three parallel arrays covering exactly the same completed prefix of the plan. Events include full post-failure route and next-hop counts and the reconstructed state digest. |
| `assertions` | A complete block per published snapshot, baseline first, in `assertion_ids` order. Keep status, scope, snapshot references and all finding data. |
| `resilience` | V1 baseline failures, ignored event count, exclusions with reasons, case coverage, named failures, preexisting failures, endpoint outages, unreachable routes and ECMP reductions. |

### Reconstruct case i

Use one-based ordinals. Event `n-1-i` has sequence i, timestamp zero, disposition
`applied` and the corresponding down type. The delta and case reference
`event-i`. The failure must equal the ith plan entry. Start anew from the
baseline. Remove only the failed link from the administrative list or only the
failed router from availability. Router failures preserve link administration.

Index baseline routes by `(router, prefix)`, both compared as text. Apply the
two disjoint, strictly key-ordered lists in the delta.

- `changed` contains a complete replacement row for each surviving route that
  differs in **any** field. Compare distance, both cost fields, origin, kind
  and the entire ordered set of `(neighbor, link, interface)` next hops. An
  equal-width interface swap counts. An identical replacement is invalid.
- `withdrawn` contains just `router` and `prefix` for every vanished row,
  including those at a failed source or origin. Reject duplicate, overlapping
  or unknown keys. A failure only removes connectivity in this model. It cannot
  add a previously unreachable route. Treat an addition as a computation error.
- Copy every other row unchanged. Preserve v1 lexical row order, connected
  delivery and parallel interfaces. A completed case with two empty lists has
  unchanged routes. A missing case has **unknown** routes.

For example, in [shared-downstream](../examples/shared-downstream.yaml),
losing `l0` replaces both routes at `r0`. Their metrics are unchanged, but
each now uses two interfaces instead of three. Losing `l5` independently
withdraws eight routes and leaves both connected rows at `r4` intact.

Recompute the v1 snapshot digest over exactly the reconstructed
`administratively_up_links`, `available_routers` and `routes` object. Check the
event counts and all references to that digest. Hash the **compact document**
using [v1 canonical encoding and digest omission rules](model.md#deterministic-data-and-hashes).
Include the discriminator, version, plan, coverage and all deltas. Each finding
repeats this document's digest and carries the proposed argv
`["routeproof","n-1","<scenario>","--out","<output>","--compact"]`.
Expansion restores v1 argv and recomputes the v1 document and finding digests.
State hashes survive expansion unchanged. The trailing file newline is outside
the hash.

### Coverage and verdict

For P planned failures, C committed cases, B published baselines (zero or one)
and A declared requirements, enforce all of the following.

- Requested cases equal P. Completed cases equal C, with 0 ≤ C ≤ P. All three
  case arrays have length C. If B is zero, C must be zero.
- Requested snapshots equal P + 1. Completed snapshots equal B + C. Both
  counts are mandatory on every run. There are exactly A × (B + C) assertion
  records with matching IDs, snapshot IDs and hashes. Use checked arithmetic.
- A complete sweep requires B = 1, C = P and no incomplete evaluations.
  Preflight rejection can leave no baseline. A partial result, a computation
  limit or an incomplete evaluation always yields `incomplete` with a nonempty
  reason and exit 3, even if failures are already known. Exit 2 covers invalid
  inputs and arguments. I/O failure exits 3 and may leave no usable artifact.
- Otherwise apply [v1 scope and verdict rules](model.md#automatic-single-failure-testing-n1).
  A baseline or new network failure yields `fail` and exit 1. Preserve
  preexisting failures and source-before-destination outage precedence.
  Endpoint outages alone do not fail the sweep. All other complete runs
  yield `pass` and exit 0. Warn when A is zero.
- Derive both impact lists over **surviving endpoints** only. A withdrawal
  there is an unreachable route. A baseline first-hop count above one that
  decreases is a reduction, including a drop to zero. A remaining count below
  two loses redundancy. Parallel interfaces count separately. The lists do
  not establish end-to-end disjointness.

## Verification boundaries

**Writer.** Use the same independent baseline copies, full SPF, routing
invariants, universal ECMP graph check and witness validation as v1. Never
infer a pass from an unchanged source route. Downstream choices can change.
Stage and charge an entire candidate, including all assertions, impacts,
witnesses and digests, before advancing any coverage counter. On a caught
failure discard the whole pending case. Process termination promises no file.

**Reader without the scenario.** Require bounded strict JSON, unique keys,
schema and digest checks, coverage, physical transitions and exact delta
reconstruction. Reconcile event counts, scopes, aggregates, impact lists,
path decisions and available component evidence against reconstructed states.
A self-consistent document can still omit a planned component, a requirement
or a valid ECMP branch if someone rewrites the evidence and its hashes.
Hashes provide consistency checks. They do not authenticate the producer or
prove topology, shortest-path correctness or exhaustive coverage.

**Verification against the source.** Normalize the original scenario and
match all three input hashes. Independently derive the plan, excluded components
and assertion domain. Recompute baseline and each covered outage from that
scenario. Compare complete rows and interface sets, physical state, all
outcomes, witnesses including component frontiers, impacts and verdicts.
Only a complete matching sweep supports an exhaustive claim for those
requirements under the model. Never upgrade an interrupted run during
verification.

## Resource policy for a production implementation

Keep the existing computation and analysis limits. Preserve cumulative work
bounds by charging every reconstructed row and logical next hop, including
unchanged ones, against the existing 2,000,000 and 8,000,000 limits. Bound
reader reconstruction by the same totals before expansion. Check input bytes
and nesting before materializing untrusted data. Merge ordered deltas with the
baseline one case at a time. Avoid allocating the full expanded history.

Budget the compact bytes separately under 64 MiB, including final stamps and
newline. Reserve space for incomplete metadata before accepting a case. If
even the initial plan and interruption record cannot fit, report exit 3 with
no result. A direct writer must encode deltas while the candidate tables are
live. Converting an already truncated v1 file cannot recover missing cases.

With R baseline routes and C cases, the route payload falls from up to
(C + 1) × R rows to R plus the changed rows and withdrawal keys. Worst-case
changes still scale as C × R. Large assertion sets, repeated partition
witnesses and impact lists can dominate. The offline experiment below measures
serialized size only. It materializes full results and gives no production
memory, throughput or admission guarantee.

## Measurements and reproduction

Measured on revision `153b57b` with Apple Clang 21 Release. Bytes include one
final newline. The two ring-64 rows use identical input. Only the full
reference helper raised its v1 output allowance to 128 MiB. All other limits
were unchanged.

| Workload | Verdict | Failures tested | Full v1 bytes | Draft bytes | Changed rows | Withdrawals |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Single router | pass | 1/1 | 1,616 | 1,633 | 0 | 1 |
| Diamond | pass | 8/8 | 14,888 | 11,420 | 8 | 7 |
| Shared downstream | fail | 11/11 | 32,911 | 22,447 | 18 | 32 |
| Ring, all assertions | fail | 32/32 | 3,731,156 | 2,518,305 | 1,666 | 554 |
| Ring-64, default cutoff | incomplete | 75/128 | 66,366,056 | 17,023,716 | 74,248 | 1,647 |
| Ring-64, full reference | fail | 128/128 | 111,437,319 | 28,280,491 | 124,930 | 8,378 |

The full ring retained 4,096 baseline rows and reconstructed 515,910
post-failure rows. The draft saved 74.6% at equal coverage. Extra coverage
fields made the single-router document slightly larger.

Run from a source checkout using the normal single-config Release build.
The small experiment needs only the CLI and Python standard library.

```sh
cmake --preset host-release
cmake --build --preset host-release
b=build/host-release
probe=tools/bench/compact_n1
python3 "$probe/measure.py" "$b/routeproof"
```

For both ring-64 runs, link the isolated helper with the same compiler and
static libraries as the build. The experiment runs the full independent
Floyd–Warshall reference and can use substantial memory.

```sh
c++ -std=c++20 -Iinclude "$probe/reference.cpp" "$b/librouteproof_core.a" \
  "$b/_deps/yaml-cpp-build/libyaml-cpp.a" -o "$b/n1-reference"
python3 "$probe/measure.py" "$b/routeproof" --reference "$b/n1-reference" \
  --out results/compact-n1-draft
```

Use a fresh output path or omit `--out`. With Python packages `jsonschema`
and `referencing` available, add `--schema` for structural validation. Use
only trusted executables and freshly generated fixtures. The experiment
checks each CLI exit code against the reported verdict. It expects the
default ring-64 run to stop at the byte limit after 75 failures and all
other CLI runs to finish. The reference helper must exit zero and produce
a complete `pass` or `fail` result.

For every measured run, expansion checks the model, scenario name and all
three input hashes against the normalized scenario. The restored v1 bytes
must match exactly. The independent N−1 oracle checks every complete run,
including the reference, and rejects inconsistent witness terminal reasons
and unexpected cycle markers. The interrupted ring must match the same
prefix of the checked reference, including assertions and witnesses after
accounting for the different document digest.

The `bench.harness_contract` CTest group exercises a small round trip on
`shared-downstream`, synthetic cutoffs and rehashed mutations. It needs
neither the ring-64 helper nor the optional schema packages. The Python
experiment is unsuitable for reading untrusted files.

Before shipping, require a bounded native writer and reader, unchanged
canonical replay and N−1 fixtures, independent reconstruction across the full
reference corpus, forged-state and witness tests, exact budget and interruption
boundaries, and measured production time and peak memory. Demonstrate all
128 ring cases directly under default limits. Keep the draft separate until
those checks and contract review are complete.
