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

## Run the diamond example

**From a binary archive.** Choose the Linux or macOS archive for your architecture,
verify its checksum, and extract it. From the extracted directory, run the commands
below. The native CLI runs without Python. [Downloads](https://github.com/saadshabir/RouteProof/releases) · [Installation and checksum instructions](docs/installation.md)

```sh
export PATH="$PWD/bin:$PATH"
scenario=share/routeproof/examples/diamond-failures.yaml
routeproof --version
```

**From source.** The launcher requires Git, Python 3.9+, CMake 3.25.2+, Ninja
1.11.1+, and GCC 12.5.0+, upstream Clang 18.1.8+, or Apple Clang 21.0.0+.
The first build fetches pinned dependencies.

```sh
git clone https://github.com/saadshabir/RouteProof.git
cd RouteProof
python3 tools/run.py build
export PATH="$PWD/build/host-release:$PATH"
scenario=examples/diamond-failures.yaml
```

With either setup, replay the five events in the diamond. Use a fresh output
directory. The simulation writes `result.json` and exits **1** because the
scenario deliberately breaks its reachability requirement.

```sh
routeproof simulate "$scenario" --out results/diamond
routeproof explain results/diamond/result.json --assertion a-to-d
```

Router `a` must reach `10.10.4.1`, which belongs to a prefix on router `d`.
The explanation distinguishes a partition from an unavailable destination.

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
routeproof summary results/diamond-n-1/result.json
```

## Inspect a scenario or result

| Command | What it shows |
| --- | --- |
| `routeproof validate "$scenario" --normalized` | Validates the input and prints the normalized scenario. |
| `routeproof routes "$scenario"` | Lists baseline routes, metrics, and all equal-cost next-hop interfaces. |
| `routeproof summary results/diamond/result.json` | Summarizes route changes and affected assertions across the replay. |
| `routeproof compare results/diamond/result.json results/diamond/result.json --from event-1 --to event-2` | Shows which routes disappeared and which assertions began failing when the second link went down. |

Use `routeproof compare before.yaml after.yaml --scenarios` to compare two
scenario baselines. The canonical `result.json` is deterministic across
repeated runs. Its sibling `run.json` records timing and provenance.
[Result formats, snapshot selectors, and exit codes](docs/model.md)

## Development and validation

From a checkout, run `python3 tools/run.py test` for the test suite or
`python3 tools/run.py demo --out results/diamond-demo` to check all six
snapshots and verify that two replays produce byte-identical results.

Independent routing tests compare costs and complete next-hop sets against a
Floyd–Warshall reference. Two recorded Linux runs also matched FRRouting across
27 snapshots and 687 comparisons per run, covering OSPF, Zebra, and kernel
forwarding. [Routing tests](evidence/routing/routing-validation.md) · [Linux validation results](evidence/linux/README.md)

- [Scenario fixtures](examples/input/README.md) and [JSON schemas](schemas/) for writing inputs and consuming results
- [FRRouting lab guide](docs/validation.md) and [local Linux setup](docs/local-linux-testing.md) for reproducing the comparisons
- [Benchmark guide](docs/benchmarks.md) for workloads, timing, and memory measurements
- [v0.1 acceptance checklist](docs/acceptance.md) and [evidence index](evidence/README.md) for recorded checks and their scope
