# Scenario, memory, and scaling measurements

The [2026-10-10 debloat and output optimization](../evidence/bench/debloat-optimization.md)
records fresh comparisons, launcher measurements and final-source reproduction.

Repeatable measurement tooling and its acceptance gates are complete. Native results and
clean source reproduction are recorded in [native evidence](../evidence/bench/benchmark-validation.md).
[Linux acceptance](../evidence/linux/README.md) adds authoritative peak and boundary RSS
and a clean reproduction for the 16-router small workload. Scenario processing measures converged snapshots; these times
are not network convergence, detection delays, or outage durations.

The [compact N−1 proposal](compact-n-1.md) measures how much route evidence
can fit under the output limit. Its offline experiment compares the default
ring-64 cutoff with a complete 128-failure reference and checks reconstruction
against the original v1 bytes.

On 2026-10-08, SPF buffer reuse, no-op table reuse and direct snapshot JSON
construction reduced simulation medians by 21–40% across 14 completed cells of
the unchanged scaling profile. The 256-router chain's core median fell from
17.396 to 6.493 ms; complete CLI fell from 57.964 to 38.865 ms. Canonical bytes
matched, and two large probes remained budget-skipped. Measurements used an
Apple M4 on macOS with Apple Clang 21.0.0 Release, one warmup and five fresh
processes per mode; frequency and background load were uncontrolled. Peak RSS
fell in 13 cells and increased about 6% in the assertion-heavy cell; macOS RSS
remains provisional. Raw runs are kept locally under ignored `results/`.

## Run the frozen workloads

Use an unsanitized Release build with Python 3.9+, CMake and Ninja:

```sh
cmake --preset host-release
cmake --build --preset host-release
ctest --test-dir build/host-release --output-on-failure
python3 tools/run.py bench --profile benchmarks/profiles/sparse-small.json --out results/bench-small
python3 tools/run.py bench --profile benchmarks/profiles/scaling.json --out results/bench-scaling
```

The source launcher dispatches `bench` to the checked-in Python harness using its
own Python interpreter and argument vectors. The native executable contains no
Python interpreter or harness paths and runs independently of this tooling. The same harness
can be called directly with `python3 tools/bench/run.py --binary PATH --profile
FILE --out DIR`. Profiles are strict JSON; unknown fields, duplicate keys, bools in
integer fields, unsupported shapes, and unsafe cell names are rejected. Existing
output directories are refused. `--allow-debug` is reserved for CTest smoke runs.
Published runs require the binary's CMake cache and source checkout. For a
multi-config build, the harness reads the cache one level above the executable's
configuration directory and requires `Release/` for measurements. The manifest
records the revision, dirty state and hashes for both the binary source and the
harness, including when `--binary` selects an executable built elsewhere.
Missing binary source metadata is explicitly unavailable in smoke runs.

Exit 0 means every cell completed its declared sample policy and identical result
bytes were observed. Exit 3 means the sweep is partial (including budget skips,
timeouts, resource limits, or interruption). Expected reachability failures
(`simulate` exit 1) are completed benchmark work. Invalid profiles/build selection
exit 2. Partial cells are excluded from performance summaries; their samples and
reasons remain available. Benchmark acceptance never converts a skipped workload
into a successful measurement.
Checkpoint summaries include declared, attempted and completed cell counts. A
sweep is complete only after every declared cell completes, including when an
interruption occurs between cells.

## SPF selection near the scratch limit

Run the threshold cases separately from the frozen simulation profiles. Pass
one or more Release binaries to check identical canonical output for each input.

```sh
python3 tools/bench/measure_spf.py build/host-release/routeproof --repeats 9
```

Each case starts with a hub, 1,999 spokes and one prefix on a spoke. With
2,002 available routers, the default scratch budget guarantees room for
1,999 interfaces per source. Moving a down link from a spoke to the hub
leaves the usable graph unchanged. An up link to an unavailable peer also
leaves it unchanged. Adding an isolated available router lowers the guaranteed
degree to 1,998, so only the hub needs an exact source SPF check.

Median `routes --timing` compute time in milliseconds on macOS arm64 with
Apple Clang 21 Release, one warmup and nine samples per binary, alternating
binary order. These measurements exclude parsing and serialization. Background
load was uncontrolled.

| Case | Available routers | Hub operational degree | Before (`ce1a73e`) | Phase 4 |
|---|---:|---:|---:|---:|
| Down link at a spoke | 2,002 | 1,999 | 0.172 | 0.170 |
| Down link at the hub | 2,002 | 1,999 | 121.588 | 0.170 |
| Unavailable peer at the hub | 2,002 | 1,999 | 124.228 | 0.173 |
| Extra isolated router | 2,003 | 1,999 | 134.159 | 0.288 |
| Extra active spoke | 2,002 | 2,000 | 125.144 | 0.308 |

The first four cases produced the same 2,000 route rows. The isolated-router
case added about 0.12 ms over the control for one exact check and the extra
router. The last case added one route. These are workload-specific timings.

Source SPF retains separate dense and fragmented table construction. A trial
that sorted every table took 12.64 ms on an 80-router chain with 32 interleaved
prefixes per router. Scanning prefixes in numeric order and reserving the
reachable table size took 6.04 ms (five-sample medians). For fragmented
networks, visiting only reachable origins avoids scanning unrelated prefixes.

## Saved-result readers

Run the reader benchmark separately from the frozen simulation profiles.
Pass one Release executable or several to compare builds on the same files.

```sh
python3 tools/bench/measure_readers.py build/host-release/routeproof --repeats 7
```

The first executable generates each result once, outside the timed region.
The script checks exit codes and compares stdout and stderr byte for byte
across all runs. It reports median wall time for fresh CLI processes after
one warmup per command and binary. This includes startup, reading, parsing,
digest and semantic checks, report generation and capturing the output.

The width cases hold the total at 16,384 connected routes (about 2.31 MB).
No-op events split those rows across 16, 4, 2 or 1 snapshots. The ring case
uses the scaling profile's `ring-64` result (7,842,935 bytes) and compares
the baseline to `event-1`.

Local medians in milliseconds on macOS arm64, Apple Clang 21 Release, seven
samples per column, with background load uncontrolled. The two middle columns
are development experiments using the original report indexes.

| Workload | Original at `ccef460` | SAX check then parse | Single pass | Single pass with shared indexes |
|---|---:|---:|---:|---:|
| 1,024 rows per snapshot, explain | 58.93 | 41.72 | 31.36 | 31.44 |
| 4,096 rows per snapshot, explain | 116.24 | 40.90 | 31.33 | 31.27 |
| 8,192 rows per snapshot, explain | 193.55 | 41.05 | 31.11 | 31.04 |
| 16,384 rows per snapshot, explain | 343.93 | 40.39 | 30.57 | 30.27 |
| ring-64 explain | 292.94 | 130.42 | 100.73 | 98.62 |
| ring-64 compare | 298.48 | 137.74 | 106.57 | 105.21 |
| ring-64 summary | 305.77 | 143.13 | 112.96 | 105.60 |

The original callback parser searched the parent array for discarded values
after each object. The single-pass reader uses nlohmann/json SAX events to
check depth and insert each decoded key once. Reports reuse validated assertion
groups and merge sorted route views. Unordered rows are sorted in the view
so the saved order and digest projection stay intact.

The `resilience.independent_oracle` test exercises the fragmented 16-router
N−1 case under the existing ten-second subprocess limit. On a local Ubuntu
24.04 arm64 container with Clang 19 ASan/UBSan, `explain --assertion check-0-0`
on its 5,083,582-byte result took 5.98 s before and 2.54 s after (medians
of three runs following one warmup). Both builds finished within the limit
on this host. Hosted runner timings may differ.

## Boundaries and memory

An instrumented `bench-sample FILE --out DIR` runs the exact `simulate` pipeline and
also writes `sample.json`. All runs retain full canonical JSON history and only
current/candidate C++ routing tables. Instrumentation leaves `result.json`
byte-identical to ordinary `simulate`; every warmup and repetition checks this.

- **Core processing:** C++ `steady_clock` segments covering baseline initialization,
  physical event mutation, routing recomputation and invariants for changed states
  (table reuse for no-ops), cached
  destination analysis, all assertions, and witness validation. Parsing, canonical
  JSON construction/hashing/publication, cache cleanup, final serialization and
  file writes are outside these segments. Per-event samples use the same boundary;
  the baseline is a separate sample. Core totals sum completed snapshots only.
- **Simulation:** the existing `simulate` boundary includes replay/checks, all
  canonical JSON work and serialization; it excludes input loading and file writes.
- **Complete CLI:** Python `perf_counter_ns` from process launch through a blocking
  `wait4` return, covering loading, validation, simulation, serialization and output
  writes. A waiter thread records completion without a polling interval added to
  each duration. Scheduling/launch overhead remains included. Outputs use ordinary
  buffered writes without `fsync`, on the filesystem named in the run manifests.
- **Peak RSS:** `wait4`'s per-process high-water RSS, normalized to bytes (Linux KiB;
  macOS bytes). The reported peak distribution comes from ordinary CLI processes.
  Instrumented high-water samples are also preserved separately.
- **Steady RSS:** after parsing/loading, and after routing/checks for each snapshot.
  The latter retains prior JSON history, the current candidate JSON/assertion
  buffers, routing tables and destination cache before publication. Linux uses
  `/proc/self/status`; macOS uses `mach_task_basic_info`. These are boundary samples,
  not a claim about a long-lived service reaching equilibrium. Missing readings
  are `null`. macOS RSS is provisional; authoritative memory requires Linux.

RSS includes parser allocations, shared next-hop storage, scratch space, allocator
arenas, JSON, and runtime overhead. No table-allocation bytes or bytes-per-route
claim is made. Logical next-hop references count every prefix reference even when
prefixes at one origin share an immutable set. Timing runs are single-threaded
inside the engine; the external harness uses one waiter thread. Clocks, CPU/RAM,
OS/kernel, compiler flags, dependencies and power settings are in `manifest.json`.
Frequency/boost and background load are uncontrolled on the published native host.

Instrumentation adds clock reads per assertion, counters, and RSS samples. Each
repetition runs an instrumented process and a separate ordinary CLI process in
that fixed order. Their simulation-time distributions and median ratio are saved
as diagnostics; host variation prevents treating that ratio as exact probe cost.
No subtraction is applied to raw times. RSS guard polling runs every 100 ms and may
briefly miss a spike; the final high-water check still marks a memory-limit failure.
The final recorded process duration is also checked against the timeout, even if
the process exited successfully before the monitor observed the deadline.
On macOS the guard uses `ps`; on Linux it reads procfs. This overhead and waiter
thread scheduling are included in CLI durations.

## Workload dimensions and budgets

The frozen `routeproof_workload_v1` generator uses integer arithmetic. Sparse graph
selection uses xorshift32 with shifts `(13,17,5)`, uint32 truncation after left
shifts, nonzero seed, and modulo endpoint selection. Its algorithm and seed are
saved, alongside raw and parser-normalized scenarios and SHA-256 digests. Other
shapes do not use random draws. Each topology has a gateway leaf with a single
attachment link so a fixed-length trace includes a real partition at every size.
The ring/grid/sparse/ladder portion occupies the remaining routers.

The sweep covers chain sizes 16/64/256/1024, ring, grid, diamond ladder and sparse
connected random graphs. Separate cells vary prefixes per origin, selected versus
all origins, ladder width 2/4, sparse density, selected versus every destination
from every declared router, and trace length. Down sources remain assertions and
fail explicitly. Topology scaling keeps the eight-event trace fixed. Each cycle
contains internal link down/up, gateway partition/recovery, origin router down/up,
and two explicit no-ops: six effective events and two no-ops. The long-trace cell
uses four cycles. Timestamps annotate order without sleeps. No-op timings remain
visible and no-ops are excluded from effective-event counters.

Profiles cap per-process wall time and memory, estimated retained routes/output,
and estimated SPF work. Estimates use `R*P*(events+1)` route rows, maximum physical
degree as a next-hop bound, conservative JSON/RSS allowances and
`R*(R+2L)*(events+1)` work units. These are screening estimates, not measured
allocation or time predictions. Default engine/parser/output limits also apply.
The harness kills its owned child process group on timeout or memory guard failure
and saves commands, stderr and process status. Signal/OOM ambiguity is labeled
`oom_or_signal`; it is not asserted to be a kernel OOM without additional evidence.
SIGINT/SIGTERM interruptions checkpoint the active cell and stop the sweep.

Every attempted cell has R, physical L/directed arcs, P, events, assertions,
destination coverage, config/seed, and screening estimates. Completed cells also
report per-snapshot actual route/next-hop counts, maximum observed ECMP width,
available routers, analyses, failed assertions and retained history. Larger probes
are workload attempts, not promised capacity. The matrix is intentionally bounded.

## Samples and reproduction

Each completed cell has one fixed fresh-process warmup per mode and five measured
fresh processes per mode. Published values are median, minimum, maximum, and median
absolute deviation. Five repetitions do not support p99 claims. Raw per-process
commands, exit codes, output hashes, timings, RSS and all per-snapshot samples stay
in `summary.json`, `scenario-timings.csv`, `event-timings.csv`, `memory.csv`, and the
individual process/run/sample manifests. One canonical result per cell is retained;
repeated copies are deleted after recording their hashes. Warmups are excluded
from CSV statistics but kept in the JSON and raw manifests. Raw timings, including
failed probes, are never replaced by an aggregate.

Reproduce the small profile from a fresh clean checkout/build, then compare:

```sh
python3 tools/bench/compare_runs.py results/bench-small /path/to/clean/results/bench-small --cell sparse-small-16
```

The validator requires an unsanitized Release build, clean reproduction source
and harness checkouts, a distinct binary path, equal source-input/generator/workload hashes, complete
raw sample coverage and identical canonical bytes. It checks reported aggregates
against raw samples, including simulation distributions and the instrumentation
ratio. It reconciles per-snapshot and aggregate counters with the retained
canonical result, and simulation timings with the raw run/sample manifests.
Completed processes must respect the recorded time/memory budgets. Timing equality
is not required and no regression threshold is imposed. Both binary and harness
source-input manifests cover code, tests, profiles, schemas and build
configuration; raw scenario hashes cover actual measurement inputs. Dependency
commits are recorded separately. The selected evidence retains historical source
manifests and clean-build/reproduction command records.
Historical bundles predating separate harness provenance remain comparable to
each other; they cannot be mixed with the new provenance format.

Full generated runs live under ignored `results/`. The published bundle retains
small raw evidence, source manifests and checksums. Historical compressed source
and scaling bundles were removed during privacy cleanup; generate fresh runs with
the committed profiles and commands above. The original native
measurements used the reference implementation before optimization.
