#include "lookup.hpp"
#include <algorithm>

namespace routeproof::forwarding {
namespace {
using SharedHops = std::shared_ptr<const spf::NextHopSet>;

void charge_routes(Tables& tables, const RoutingLimits& limits, std::size_t count, std::size_t width) {
    if (count == 0) { return; }
    if (count > limits.max_route_entries - tables.route_entries ||
        width > (limits.max_next_hop_references - tables.next_hop_references) / count) {
        throw spf::ResourceLimit("forwarding table route/next-hop budget exceeded");
    }
    tables.route_entries += count;
    tables.next_hop_references += count * width;
}

// Each reachable source/origin pair owns one set, but every prefix charges
// its full width against the logical next-hop budget.
SharedHops charge_origin(Tables& tables, const RoutingLimits& limits, std::size_t count,
                         bool local, const spf::NextHopSet& first_hops, const SharedHops& empty) {
    if (count == 0) { return {}; }
    if (!local && first_hops.empty()) {
        throw std::logic_error("reachable remote origin has no first hops");
    }
    charge_routes(tables, limits, count, first_hops.size());
    return local ? empty : std::make_shared<const spf::NextHopSet>(first_hops);
}

void append_route(Tables& tables, model::RouterIndex source, model::PrefixIndex index,
                  const model::Prefix& prefix, spf::Distance distance, const SharedHops& hops) {
    const auto protocol_cost = spf::checked_add(distance, prefix.stub_cost);
    if (protocol_cost >= 0x00ffffffU) { throw std::overflow_error("route cost reaches OSPF infinity"); }
    const bool local = source == prefix.origin;
    tables.routers[source].push_back(Route{index, local ? RouteKind::connected : RouteKind::ospf,
        distance, local ? 0U : protocol_cost, protocol_cost, hops});
}

bool use_origin_spf(const model::Topology& topology, const spf::PhysicalState& state,
                    std::size_t available, std::size_t origins, const RoutingLimits& limits) {
    if (origins == available) { return false; }
    if (available == 1) { return true; }

    // Each other available router can inherit at most one first hop per
    // operational outgoing interface. Divide to avoid overflowing the product.
    const auto degree_limit = limits.max_scratch_next_hops / (available - 1);
    std::vector<model::RouterIndex> uncertain;
    for (model::RouterIndex source = 0; source < state.available_routers.size(); ++source) {
        const auto& arcs = topology.adjacency[source];
        if (!state.available_routers[source] || arcs.size() <= degree_limit) { continue; }
        std::size_t degree = 0;
        for (const auto& arc : arcs) {
            if (!state.administratively_up_links[arc.link] || !state.available_routers[arc.neighbor]) { continue; }
            if (++degree > degree_limit) {
                uncertain.push_back(source);
                break;
            }
        }
        // Exact checks plus reverse SPF must save at least one traversal.
        if (uncertain.size() >= available - origins) { return false; }
    }

    spf::Workspace scratch;
    Tables minimum;
    for (const auto source : uncertain) {
        try {
            spf::compute(topology, state, source, scratch, limits.max_scratch_next_hops);
        } catch (const spf::ResourceLimit&) {
            // An earlier skipped source might have exhausted a table budget.
            return false;
        }
        // Checked sources alone give a lower bound on table usage. They run
        // in source order and skipped sources cannot exhaust scratch, so a
        // table failure here is final. No routes or hop sets need copying.
        for (const auto origin : scratch.order) {
            charge_routes(minimum, limits, topology.prefixes_by_origin[origin].size(),
                          scratch.first_hops[origin].size());
        }
    }
    return true;
}

void compute_by_origin(const model::Topology& topology, const spf::PhysicalState& state,
                       const RoutingLimits& limits, const std::vector<model::RouterIndex>& origins,
                       const SharedHops& empty, Tables& tables) {
    spf::Workspace scratch;
    spf::NextHopSet first_hops;
    for (const auto origin : origins) {
        const auto& prefixes = topology.prefixes_by_origin[origin];
        spf::compute_to_origin(topology, state, origin, scratch);
        for (const auto source : scratch.order) {
            const auto distance = scratch.distances[source];
            first_hops.clear();
            if (source != origin) {
                // Built adjacency is already ordered by (neighbor, link, interface).
                for (const auto& arc : topology.adjacency[source]) {
                    const auto onward = scratch.distances[arc.neighbor];
                    if (state.administratively_up_links[arc.link] && onward < distance &&
                        distance - onward == arc.cost) {
                        first_hops.push_back({arc.neighbor, arc.link, arc.outgoing_interface});
                    }
                }
            }
            const auto hops = charge_origin(tables, limits, prefixes.size(), source == origin, first_hops, empty);
            if (origins.size() == 1) { tables.routers[source].reserve(prefixes.size()); }
            for (const auto index : prefixes) {
                append_route(tables, source, index, topology.scenario.prefixes[index], distance, hops);
            }
        }
    }
    if (origins.size() > 1) {
        for (auto& entries : tables.routers) { std::ranges::sort(entries, {}, &Route::prefix); }
    }
}

void compute_by_source(const model::Topology& topology, const spf::PhysicalState& state,
                       const RoutingLimits& limits, const SharedHops& empty, Tables& tables) {
    spf::Workspace scratch;
    std::vector<SharedHops> shared(tables.routers.size());
    const auto& prefixes = topology.scenario.prefixes;
    for (model::RouterIndex source = 0; source < tables.routers.size(); ++source) {
        if (!state.available_routers[source]) { continue; }
        spf::compute(topology, state, source, scratch, limits.max_scratch_next_hops);
        const auto before = tables.route_entries;
        for (const auto origin : scratch.order) {
            const auto count = topology.prefixes_by_origin[origin].size();
            shared[origin] = charge_origin(tables, limits, count, source == origin,
                                           scratch.first_hops[origin], empty);
        }
        const auto reachable = tables.route_entries - before;
        auto& entries = tables.routers[source];
        entries.reserve(reachable);
        const auto append = [&](model::PrefixIndex index) {
            const auto origin = prefixes[index].origin;
            append_route(tables, source, index, prefixes[index], scratch.distances[origin], shared[origin]);
        };
        if (reachable >= prefixes.size() - reachable) {
            // Scan numeric indices directly for dense tables.
            for (model::PrefixIndex index = 0; index < prefixes.size(); ++index) {
                if (scratch.distances[prefixes[index].origin] != spf::infinity) { append(index); }
            }
        } else {
            // Avoid scanning unrelated prefixes in small components.
            for (const auto origin : scratch.order) {
                for (const auto index : topology.prefixes_by_origin[origin]) { append(index); }
            }
            std::ranges::sort(entries, {}, &Route::prefix);
        }
    }
}
}

const Route* lookup(const Tables& tables, const model::RouterIndex router,
                    const model::PrefixIndex prefix) {
    const auto& entries = tables.routers.at(router);
    const auto it = std::lower_bound(entries.begin(), entries.end(), prefix,
        [](const Route& route, const model::PrefixIndex key) { return route.prefix < key; });
    return it != entries.end() && it->prefix == prefix ? &*it : nullptr;
}
const Route* lookup(const model::Topology& topology, const Tables& tables,
                    const model::RouterIndex router, const model::IPv4Address destination) {
    const auto prefix = topology.scenario.prefix_containing(destination);
    return prefix ? lookup(tables, router, *prefix) : nullptr;
}
Tables baseline_for_origin(const model::Topology& topology, model::RouterIndex origin) {
    const auto state = spf::initial_state(topology);
    const RoutingLimits limits;
    const auto routers = topology.scenario.routers.size();
    const auto prefixes = topology.scenario.prefixes.size();
    // Preserve full-baseline failures, including scratch failures at unrelated
    // sources. Each prefix uses at most one route per router and one next hop
    // per directed arc. Each outgoing interface can reach at most R-1 peers.
    if (!prefixes || routers > limits.max_route_entries / prefixes ||
        topology.scenario.links.size() > limits.max_next_hop_references / prefixes / 2 ||
        (routers > 1 && std::ranges::any_of(topology.adjacency, [&](const auto& arcs) {
            return arcs.size() > limits.max_scratch_next_hops / (routers - 1);
        }))) {
        return compute(topology, state, limits);
    }

    Tables tables;
    tables.routers.resize(routers);
    compute_by_origin(topology, state, limits, {origin}, std::make_shared<const spf::NextHopSet>(), tables);
    validate(topology, state, tables);
    return tables;
}

Tables compute(const model::Topology& topology, const spf::PhysicalState& state,
               const RoutingLimits& limits) {
    if (state.available_routers.size() != topology.scenario.routers.size() ||
        state.administratively_up_links.size() != topology.scenario.links.size()) {
        throw std::invalid_argument("forwarding state dimensions do not match topology");
    }
    Tables tables;
    tables.routers.resize(topology.scenario.routers.size());
    const auto empty = std::make_shared<const spf::NextHopSet>();
    std::vector<model::RouterIndex> origins;
    std::size_t available = 0;
    for (model::RouterIndex router = 0; router < tables.routers.size(); ++router) {
        if (!state.available_routers[router]) { continue; }
        ++available;
        if (!topology.prefixes_by_origin[router].empty()) { origins.push_back(router); }
    }
    if (available == 0) { return tables; }
    if (use_origin_spf(topology, state, available, origins.size(), limits)) {
        compute_by_origin(topology, state, limits, origins, empty, tables);
    } else {
        compute_by_source(topology, state, limits, empty, tables);
    }
    validate(topology, state, tables);
    return tables;
}
void validate(const model::Topology& topology, const spf::PhysicalState& state,
              const Tables& tables) {
    for (model::RouterIndex source = 0; source < tables.routers.size(); ++source) {
        for (const auto& route : tables.routers[source]) {
            for (const auto& hop : *route.next_hops) {
                const auto* onward = lookup(tables, hop.neighbor, route.prefix);
                const auto& link = topology.scenario.links.at(hop.link);
                const bool forward = link.a == source && link.b == hop.neighbor &&
                                     link.interface_a == hop.outgoing_interface;
                const bool reverse = link.b == source && link.a == hop.neighbor &&
                                     link.interface_b == hop.outgoing_interface;
                if ((!forward && !reverse) || !state.available_routers[source] ||
                    !state.available_routers[hop.neighbor] || !state.administratively_up_links[hop.link] ||
                    !onward || onward->distance_to_origin >= route.distance_to_origin ||
                    spf::checked_add(onward->distance_to_origin, forward ? link.cost_ab : link.cost_ba) !=
                        route.distance_to_origin) {
                    throw std::logic_error("forwarding next hop violates shortest-path rank invariant");
                }
            }
        }
    }
}
}  // namespace routeproof::forwarding
