#include "routeproof/forwarding/table.hpp"
#include "routeproof/input/scenario_loader.hpp"
#include "routeproof/output/baseline.hpp"
#include <algorithm>
#include <iostream>
#include <limits>
#include <utility>
#include <vector>

namespace {
void require(bool condition, const char* message) {
    if (!condition) { throw std::runtime_error(message); }
}
template<class Exception, class Function>
void rejects(Function function, const char* message) {
    try { function(); } catch (const Exception&) { return; }
    throw std::runtime_error(message);
}
void check_prefix_order() {
    using namespace routeproof;
    const auto loaded = input::parse_scenario(R"(
schema_version: 1
model: ospf_spf_v1
name: interleaved-origins
routers:
  - {id: a, router_id: 0.0.0.1}
  - {id: b, router_id: 0.0.0.2}
  - {id: c, router_id: 0.0.0.3}
links:
  - {id: ab, a: a, b: b, cost_ab: 1, cost_ba: 2}
  - {id: ac, a: a, b: c, cost_ab: 3, cost_ba: 4}
prefixes:
  - {prefix: 10.0.10.0/24, origin: b, stub_cost: 1}
  - {prefix: 10.0.2.0/24, origin: b, stub_cost: 2}
  - {prefix: 10.0.5.1/32, origin: c, stub_cost: 3}
events: []
assertions:
  - {id: last, type: must_reach, source: a, destination: 10.0.10.255, quantifier: all, scope: every_snapshot}
)");
    const auto& topology = loaded.topology;
    const auto& assertion = topology.scenario.assertions.at(0);
    const auto source = assertion.source;
    require(topology.prefixes_by_origin.at(topology.router_index_by_id.at("b")) ==
            std::vector<model::PrefixIndex>{0, 2}, "origin prefixes must follow numeric network order");
    require(assertion.destination_prefix == 2, "assertion must resolve to the last numeric prefix");
    auto state = spf::initial_state(topology);
    const auto all = forwarding::compute(topology, state);
    const auto& routes = all.routers[source];
    const auto lookup = [&](model::IPv4Address address) {
        return forwarding::lookup(topology, all, source, address);
    };
    require(routes.size() == 3 && lookup({0x0a000200U}) == &routes[0] &&
            lookup({0x0a000501U}) == &routes[1] && lookup(assertion.destination) == &routes[2],
            "address lookup must match numeric table order across origins");
    require(!lookup({0x0a0001ffU}) && !lookup({0x0a000502U}) && !lookup({0x0a000b00U}),
            "address outside declared prefixes matched a route");

    state.available_routers[topology.router_index_by_id.at("c")] = false;
    const auto single = forwarding::compute(topology, state, {4, 2, 2});
    const auto& remaining = single.routers[source];
    require(remaining.size() == 2 && remaining[0].prefix == 0 && remaining[1].prefix == 2 &&
            !forwarding::lookup(topology, single, source, {0x0a000501U}) &&
            forwarding::lookup(topology, single, source, assertion.destination) == &remaining[1],
            "one active origin must preserve noncontiguous prefix indices");
}
void check_mixed_spf_workspace() {
    using namespace routeproof;
    model::Scenario scenario;
    for (unsigned i = 0; i < 16; ++i) {
        scenario.routers.push_back({"r" + std::to_string(i), i + 1, true});
    }
    scenario.links.push_back({"l", 0, 1, 2, 3, true, "l@r0", "l@r1"});
    scenario.prefixes.push_back({{{0x0a000000U}, 24}, 1, 1});
    const auto topology = model::build_topology(std::move(scenario));
    const auto state = spf::initial_state(topology);
    spf::Workspace workspace;
    workspace.distances.resize(topology.scenario.routers.size());
    spf::compute(topology, state, 0, workspace);
    require(workspace.distances[1] == 2 && workspace.distances[2] == spf::infinity &&
            workspace.first_hops[1].size() == 1, "pre-sized SPF buffers changed reachability");

    const auto forward_hops = workspace.first_hops;
    spf::compute_to_origin(topology, state, 0, workspace);
    require(workspace.distances[1] == 3 && workspace.first_hops == forward_hops,
            "reverse SPF must preserve forward first hops");
    spf::compute_to_origin(topology, state, 2, workspace);
    require(workspace.distances[1] == spf::infinity && workspace.first_hops == forward_hops,
            "disjoint reverse SPF retained distances or changed forward first hops");
    spf::compute(topology, state, 2, workspace, 0);
    require(std::ranges::all_of(workspace.first_hops, [](const auto& hops) { return hops.empty(); }),
            "forward SPF retained first hops across reverse traversals");
}
void check_unavailable_sources() {
    // This valid topology stays cheap only if unavailable sources are skipped.
    // CTest's timeout catches quadratic work without a host-specific timing assertion.
    constexpr std::size_t count = 100'000U;
    routeproof::model::Scenario scenario;
    scenario.name = "unavailable-sources";
    scenario.routers.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        scenario.routers.push_back({"r" + std::to_string(index),
            static_cast<std::uint32_t>(index + 1), false});
    }
    scenario.prefixes.push_back({{{0x0a000000U}, 24}, 0, 1});
    const auto topology = routeproof::model::build_topology(std::move(scenario));
    auto state = routeproof::spf::initial_state(topology);
    auto limits = routeproof::forwarding::RoutingLimits{0, 0, 0};
    const auto unavailable = routeproof::forwarding::compute(topology, state, limits);
    require(unavailable.routers.size() == count && unavailable.route_entries == 0 &&
            unavailable.next_hop_references == 0 &&
            std::all_of(unavailable.routers.begin(), unavailable.routers.end(),
                [](const auto& entries) { return entries.empty(); }),
            "all-down topology must retain empty tables without consuming routing budgets");
    auto bad_state = state;
    bad_state.available_routers.pop_back();
    rejects<std::invalid_argument>([&]{ (void)routeproof::forwarding::compute(topology, bad_state); },
        "all-down topology accepted mismatched router state dimensions");
    bad_state = state;
    bad_state.administratively_up_links.push_back(false);
    rejects<std::invalid_argument>([&]{ (void)routeproof::forwarding::compute(topology, bad_state); },
        "all-down topology accepted mismatched link state dimensions");
    state.available_routers[0] = true;
    limits.max_route_entries = 1;
    const auto restored = routeproof::forwarding::compute(topology, state, limits);
    const auto* local = routeproof::forwarding::lookup(restored, 0, 0);
    require(restored.route_entries == 1 && restored.next_hop_references == 0 && local &&
            local->kind == routeproof::forwarding::RouteKind::connected,
            "restoring one origin must calculate its connected route");
}
}
int main(int argc, char** argv) {
    try {
        require(argc == 2, "expected fixture");
        const auto loaded = routeproof::input::load_scenario(argv[1]);
        const auto& topology = loaded.topology;
        const auto source = topology.router_index_by_id.at("r0");
        const auto origin = topology.router_index_by_id.at("r5");
        auto state = routeproof::spf::initial_state(topology);
        const auto baseline = routeproof::forwarding::compute(topology, state);
        rejects<std::invalid_argument>([&]{ (void)routeproof::output::baseline_json(loaded, state, {}); },
            "baseline serializer accepted a missing router table");
        auto oversized = baseline;
        oversized.routers.emplace_back();
        rejects<std::invalid_argument>([&]{ (void)routeproof::output::baseline_json(loaded, state, oversized); },
            "baseline serializer accepted an extra router table");
        const auto& owned = topology.prefixes_by_origin[origin];
        const auto* first = routeproof::forwarding::lookup(baseline, source, owned[0]);
        const auto* second = routeproof::forwarding::lookup(baseline, source, owned[1]);
        require(first && second && first->next_hops == second->next_hops, "prefixes must share immutable ECMP sets");
        require(first->next_hops->size() == 2 && first->distance_to_origin == 4, "merged ECMP loses alternatives");
        require(routeproof::forwarding::lookup(topology, baseline, source,
            topology.scenario.prefixes[owned[0]].network.network) == first, "address lookup failed");
        require(!routeproof::forwarding::lookup(topology, baseline, source, {0xffffffffU}), "unknown destination matched");
        const auto* local = routeproof::forwarding::lookup(baseline, origin, owned[0]);
        require(local && local->kind == routeproof::forwarding::RouteKind::connected &&
                local->metric == 0 && local->protocol_cost == topology.scenario.prefixes[owned[0]].stub_cost &&
                local->next_hops->empty(), "connected delivery metadata wrong");
        for (std::size_t link = 0; link < topology.scenario.links.size(); ++link) {
            state.administratively_up_links[link] = false;
            const auto removed = routeproof::forwarding::compute(topology, state);
            for (std::size_t router = 0; router < baseline.routers.size(); ++router) {
                for (const auto& route : removed.routers[router]) {
                    const auto* previous = routeproof::forwarding::lookup(baseline, router, route.prefix);
                    require(previous && route.distance_to_origin >= previous->distance_to_origin,
                            "link removal reduced distance");
                }
            }
            state.administratively_up_links[link] = true;
        }
        state.available_routers[origin] = false;
        const auto unavailable = routeproof::forwarding::compute(topology, state);
        require(unavailable.routers[origin].empty() &&
                !routeproof::forwarding::lookup(unavailable, source, owned[0]), "down origin still routable");
        state.available_routers[origin] = true;
        const auto restored = routeproof::forwarding::compute(topology, state);
        require(restored.route_entries == baseline.route_entries &&
                restored.next_hop_references == baseline.next_hop_references, "restoration counters differ");
        auto limits = routeproof::forwarding::RoutingLimits{};
        limits.max_route_entries = baseline.route_entries;
        limits.max_next_hop_references = baseline.next_hop_references;
        (void)routeproof::forwarding::compute(topology, state, limits);
        --limits.max_route_entries;
        rejects<routeproof::spf::ResourceLimit>([&]{ (void)routeproof::forwarding::compute(topology, state, limits); },
            "route budget did not reject at boundary");
        ++limits.max_route_entries;
        --limits.max_next_hop_references;
        rejects<routeproof::spf::ResourceLimit>([&]{ (void)routeproof::forwarding::compute(topology, state, limits); },
            "next-hop budget did not reject at boundary");
        limits = {};
        limits.max_scratch_next_hops = 0;
        rejects<routeproof::spf::ResourceLimit>([&]{ (void)routeproof::forwarding::compute(topology, state, limits); },
            "scratch budget did not reject");
        auto sparse_scenario = topology.scenario;
        std::erase_if(sparse_scenario.prefixes, [origin](const auto& prefix) { return prefix.origin != origin; });
        const auto sparse_topology = routeproof::model::build_topology(std::move(sparse_scenario));
        rejects<routeproof::spf::ResourceLimit>([&] {
            (void)routeproof::forwarding::compute(sparse_topology, state, limits);
        }, "destination-rooted routing bypassed the source scratch budget");
        // An exhausted reused workspace must recover, and merged ECMP must
        // consume exactly the number of unique scratch next-hop references.
        routeproof::spf::Workspace workspace;
        routeproof::spf::compute(topology, state, source, workspace);
        const auto distances = workspace.distances;
        const auto first_hops = workspace.first_hops;
        std::size_t scratch_hops = 0;
        for (const auto& set : first_hops) { scratch_hops += set.size(); }
        require(scratch_hops > 0, "fixture has no scratch next hops");
        routeproof::spf::compute(topology, state, source, workspace, scratch_hops);
        require(workspace.distances == distances && workspace.first_hops == first_hops,
                "exact scratch budget changed ECMP");
        rejects<routeproof::spf::ResourceLimit>([&] {
            routeproof::spf::compute(topology, state, source, workspace, scratch_hops - 1);
        }, "scratch budget accepted one fewer reference");
        routeproof::spf::compute(topology, state, origin, workspace);
        routeproof::spf::compute(topology, state, source, workspace);
        require(workspace.distances == distances && workspace.first_hops == first_hops,
                "workspace reuse retained previous source or partial ECMP state");
        auto down_source = state;
        down_source.available_routers[source] = false;
        routeproof::spf::compute(topology, down_source, source, workspace, 0);
        require(workspace.order.empty() &&
                std::all_of(workspace.distances.begin(), workspace.distances.end(), [](const auto distance) {
                    return distance == routeproof::spf::infinity;
                }) && std::all_of(workspace.first_hops.begin(), workspace.first_hops.end(),
                    [](const auto& set) { return set.empty(); }),
                "unavailable source retained prior workspace state");
        auto bad_state = state;
        bad_state.available_routers.pop_back();
        rejects<std::invalid_argument>([&]{ (void)routeproof::forwarding::compute(topology, bad_state); },
            "state dimension mismatch accepted");
        rejects<std::invalid_argument>([&]{ (void)routeproof::output::baseline_json(loaded, bad_state, baseline); },
            "baseline serializer accepted mismatched router state dimensions");
        bad_state = state;
        bad_state.administratively_up_links.pop_back();
        rejects<std::invalid_argument>([&]{ (void)routeproof::output::baseline_json(loaded, bad_state, baseline); },
            "baseline serializer accepted mismatched link state dimensions");
        rejects<std::overflow_error>([]{ (void)routeproof::spf::checked_add(routeproof::spf::infinity-1, 1); },
            "distance overflow accepted");
        auto corrupt = baseline;
        const auto prefix_index = owned[0];
        for (auto& route : corrupt.routers[source]) {
            if (route.prefix == prefix_index) { route.distance_to_origin = 0; }
        }
        rejects<std::logic_error>([&]{ routeproof::forwarding::validate(topology, state, corrupt); },
            "rank invariant accepted corruption");
        check_prefix_order();
        check_mixed_spf_workspace();
        check_unavailable_sources();
        std::cout << "PASS routing contract: shared sets, lookup, connected cost, removal/restoration, resource boundaries, rank/overflow checks, 100000 unavailable sources and state dimensions\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL routing contract: " << error.what() << '\n';
        return 1;
    }
}
