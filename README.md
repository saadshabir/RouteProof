# RouteProof

RouteProof checks whether traffic can still reach a destination after links or routers fail.
Describe a topology and its reachability requirements in YAML or JSON. The C++20 engine
computes the converged routes for a single IPv4 OSPF-style area and checks every
equal-cost multipath (ECMP) forwarding branch. A failed check includes a witness
showing where delivery breaks.

Use `simulate` to replay a specific sequence of failures and restorations. Use
`n-1` to test each operational link and available router independently from the
same starting topology. Both evaluate forwarding after convergence. Detection
delays and transient routing behavior are outside the [model](docs/model.md).

## Build from source

The launcher requires Git, Python 3.9+, CMake 3.25.2+, Ninja
1.11.1+, and GCC 12.5.0+, upstream Clang 18.1.8+, or Apple Clang 21.0.0+.
The first build fetches pinned dependencies.

```sh
git clone https://github.com/saadshabir/RouteProof.git
cd RouteProof
python3 tools/run.py build
export PATH="$PWD/build/host-release:$PATH"
examples="$PWD/examples"
routeproof --version
```

For a standalone installation or a tested Linux or macOS workflow archive,
see [installation and checksums](docs/installation.md). From the extracted
archive, set `export PATH="$PWD/bin:$PATH"` and `examples=share/routeproof/examples`.
The native CLI runs without Python.

## Diagnose the first failure

Use a fresh output directory for each run. The diamond deliberately breaks a
requirement, so `simulate` writes `result.json` and exits **1**. The explanation
returns the same status. Run the commands separately if your shell stops on errors.

```sh
scenario="$examples/diamond-failures.yaml"
routeproof simulate "$scenario" --out results/diamond
routeproof explain results/diamond/result.json --first
```

Router `a` must reach `10.10.4.1`, which belongs to a prefix on router `d`.
At `event-2` both endpoints are up, but `a` has lost its last route. The
report shows the two original next hops and the observed boundary of the
component containing `a`. Link `bd` went down at `event-1` and `cd` at `event-2`.
Use `routeproof summary results/diamond/result.json --human` for the full timeline.

| Snapshot | Change | Next hops from `a` | Finding |
| --- | --- | --- | --- |
| Baseline | All links up | `b` and `c` | Pass |
| `event-1` | Link `bd` goes down | `c` | Pass |
| `event-2` | Link `cd` goes down | None | `no_route` |
| `event-3` | Link `bd` comes back | `b` | Pass |
| `event-4` | Router `d` goes down | None | `destination_down` |
| `event-5` | Router `d` comes back | `b` | Pass (`cd` is still down) |

Run the same topology through an N−1 sweep. All eight single failures preserve
delivery whenever both endpoints survive. The report records two endpoint
outages and six ECMP redundancy reductions. The sweep exits **0**.

```sh
routeproof n-1 "$scenario" --out results/diamond-n-1
routeproof summary results/diamond-n-1/result.json --human
```

## Why three next hops can still fail

In [shared-downstream.yaml](examples/shared-downstream.yaml), `r0` has three
equal-cost interfaces to reach `10.0.2.1`. Two go to the same neighbor.
All paths meet at `r3` and use link `l5` to reach the origin `r4`.

```text
      +-- l0 --+
      |        |
     r0-- l1 --r1-- l3 --+
      |                  r3 -- l5 -- r4
      +-- l2 --r2-- l4 --+
```

```sh
shared="$examples/shared-downstream.yaml"
routeproof routes "$shared" --from r0 --to 10.0.2.1
routeproof n-1 "$shared" --out results/shared
routeproof summary results/shared/result.json --human
```

Via `r1` the outbound costs sum to 1 + 2 + 4. Via `r2` they sum to 2 + 1 + 4.
Both distances are 7. Adding the prefix stub cost of 3 gives metric 10.
Reverse costs apply to traffic in the other direction.

The sweep exits **1**. Of 11 independent outages, losing `l5` or `r3` breaks the
requirement with both endpoints up. Those cases lose eight and six routes
respectively across the two prefixes. Losing `r0` or `r4` takes an endpoint
offline and is excluded from the network verdict. The 18 ECMP reductions
count decreases in first-hop choices across routes and cases.

**Check the requirement count.** With zero assertions a completed sweep can
pass even when routes disappear. The CLI warns about missing requirements
and the human summary still shows route losses.

## Inspect a scenario or result

| Command | What it shows |
| --- | --- |
| `routeproof validate "$scenario" --normalized` | Validates the input and prints the normalized scenario. |
| `routeproof routes "$scenario"` | Lists baseline routes, metrics, and all equal-cost next-hop interfaces. |
| `routeproof explain results/diamond/result.json --assertion a-to-d` | Shows every recorded outcome and failure witness for one requirement. |
| `routeproof summary results/diamond/result.json` | Summarizes route changes and affected assertions across the replay. |
| `routeproof compare results/diamond/result.json results/diamond/result.json --from event-1 --to event-2` | Shows which routes disappeared and which assertions began failing when the second link went down. |

Use `routeproof compare before.yaml after.yaml --scenarios` to compare two
scenario baselines. The canonical `result.json` is deterministic across
repeated runs. Its sibling `run.json` records timing and provenance.
[Result formats, snapshot selectors, and exit codes](docs/model.md)

## Development and validation

From a checkout, run `python3 tools/run.py test` with Python assertions
enabled. CTest runs up to four groups at once by default. Set
`CTEST_PARALLEL_LEVEL` to change the default or run
`python3 tools/run.py test -j1` to run the groups serially.

Run `python3 tools/run.py demo --out results/diamond-demo` to check all six
snapshots and verify that two replays produce byte-identical results.

Independent routing tests compare costs and complete next-hop sets against a
Floyd–Warshall reference. Two recorded Linux runs also matched FRRouting across
27 snapshots and 687 comparisons per run, covering OSPF, Zebra, and kernel
forwarding. [Routing tests](evidence/routing/routing-validation.md) · [Linux validation results](evidence/linux/README.md)

- [Scenario fixtures](examples/input/README.md) and [JSON schemas](schemas/) for writing inputs and consuming results
- [FRRouting lab guide](docs/validation.md) and [local Linux setup](docs/local-linux-testing.md) for reproducing the comparisons
- [Benchmark guide](docs/benchmarks.md) for workloads, timing, and memory measurements
- [v0.1 acceptance checklist](docs/acceptance.md) and [evidence index](evidence/README.md) for recorded checks and their scope
