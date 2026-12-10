#include "routeproof/forwarding/table.hpp"
#include <algorithm>
#include <numeric>
#include <span>

namespace routeproof::forwarding {
namespace {
void check_route_budget(const Tables& tables, const RoutingLimits& limits,
                        std::size_t route_count, std::size_t hops_per_route) {
    if (route_count > limits.max_route_entries - tables.route_entries ||
        (route_count && hops_per_route > (limits.max_next_hop_references - tables.next_hop_references) / route_count)) {
        throw spf::ResourceLimit("forwarding table route/next-hop budget exceeded");
    }
}

void append_route(Tables& tables, model::RouterIndex source, model::PrefixIndex index,
                  const model::Prefix& prefix, spf::Distance distance, const spf::NextHopSet& first_hops,
                  std::shared_ptr<const spf::NextHopSet>& shared) {
    const bool local = source == prefix.origin;
    const auto size = first_hops.size();
    if (!local && size == 0) {
        throw std::logic_error("reachable remote origin has no first hops");
    }
    if (!shared) { shared = std::make_shared<const spf::NextHopSet>(first_hops); }
    const auto protocol_cost = spf::checked_add(distance, prefix.stub_cost);
    if (protocol_cost >= 0x00ffffffU) { throw std::overflow_error("route cost reaches OSPF infinity"); }
    tables.routers[source].push_back(Route{index, local ? RouteKind::connected : RouteKind::ospf,
        distance, local ? 0U : protocol_cost, protocol_cost, shared});
    ++tables.route_entries;
    tables.next_hop_references += size;
}

bool scratch_budget_cannot_bind(const model::Topology& topology, const spf::PhysicalState& state,
                                std::size_t available, std::size_t limit) {
    // A source can propagate at most one first hop per outgoing interface to
    // each other available router. Use source SPF when that bound exceeds the
    // limit, so even tight custom budgets retain their original behavior.
    const auto degree_limit = available > 1 ? limit / (available - 1) : limit;
    for (model::RouterIndex source = 0; source < state.available_routers.size(); ++source) {
        if (available > 1 && state.available_routers[source] && topology.adjacency[source].size() > degree_limit) {
            return false;
        }
    }
    return true;
}

void compute_by_origin(const model::Topology& topology, const spf::PhysicalState& state,
                       const RoutingLimits& limits, const std::vector<model::RouterIndex>& origins,
                       const std::shared_ptr<const spf::NextHopSet>& empty, Tables& tables) {
    spf::Workspace scratch;
    spf::NextHopSet first_hops;
    for (const auto origin : origins) {
        std::span<const model::PrefixIndex> prefixes = topology.prefixes_by_origin[origin];
        std::vector<model::PrefixIndex> index_order;
        // A single active origin can emit every table in lookup order directly.
        if (origins.size() == 1 && !std::ranges::is_sorted(prefixes)) {
            if (prefixes.size() == topology.scenario.prefixes.size()) {
                index_order.resize(prefixes.size());
                std::iota(index_order.begin(), index_order.end(), model::PrefixIndex{0});
            } else {
                index_order.assign(prefixes.begin(), prefixes.end());
                std::ranges::sort(index_order);
            }
            prefixes = index_order;
        }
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
            auto shared = source == origin ? empty : nullptr;
            check_route_budget(tables, limits, prefixes.size(), first_hops.size());
            if (origins.size() == 1) { tables.routers[source].reserve(prefixes.size()); }
            for (const auto index : prefixes) {
                append_route(tables, source, index, topology.scenario.prefixes[index],
                             distance, first_hops, shared);
            }
        }
    }
    if (origins.size() > 1) {
        for (auto& entries : tables.routers) {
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
    for (model::PrefixIndex index = 0; index < topology.scenario.prefixes.size(); ++index) {
        if (topology.scenario.prefixes[index].network.contains(destination)) {
            return lookup(tables, router, index);
        }
    }
    return nullptr;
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
    if (origins.size() < available && scratch_budget_cannot_bind(topology, state, available, limits.max_scratch_next_hops)) {
        compute_by_origin(topology, state, limits, origins, empty, tables);
        validate(topology, state, tables);
        return tables;
    }

    spf::Workspace scratch;
    std::vector<std::shared_ptr<const spf::NextHopSet>> shared;
    for (model::RouterIndex source = 0; source < tables.routers.size(); ++source) {
        if (!state.available_routers[source]) {
            continue;
        }
        spf::compute(topology, state, source, scratch, limits.max_scratch_next_hops);
        shared.resize(tables.routers.size());
        std::size_t reachable_prefixes = 0;
        for (const auto origin : scratch.order) {
            shared[origin].reset();
            reachable_prefixes += topology.prefixes_by_origin[origin].size();
        }
        const auto append = [&](model::PrefixIndex index) {
            const auto& prefix = topology.scenario.prefixes[index];
            const auto distance = scratch.distances[prefix.origin];
            if (distance == spf::infinity) { return; }
            auto& hops = shared[prefix.origin];
            if (source == prefix.origin) { hops = empty; }
            const auto& first_hops = scratch.first_hops[prefix.origin];
            check_route_budget(tables, limits, 1, first_hops.size());
            append_route(tables, source, index, prefix, distance, first_hops, hops);
        };
        if (reachable_prefixes >= topology.scenario.prefixes.size() - reachable_prefixes) {
            // Dense tables can be built in prefix order without sorting.
            for (model::PrefixIndex index = 0; index < topology.scenario.prefixes.size(); ++index) { append(index); }
        } else {
            // SPF gives us the reachable origins. Visit only their prefixes,
            // then restore the prefix-index order required by lookup().
            for (const auto origin : scratch.order) {
                for (const auto index : topology.prefixes_by_origin[origin]) { append(index); }
            }
            std::ranges::sort(tables.routers[source], {}, &Route::prefix);
        }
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
