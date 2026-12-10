#include "baseline_document.hpp"
#include "routeproof/version.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <charconv>
#include <limits>
#include <numeric>

namespace routeproof::output {
namespace {
using Json = nlohmann::json;

void append_integer(std::string& output, spf::Distance value) {
    char digits[std::numeric_limits<spf::Distance>::digits10 + 1];
    const auto end = std::to_chars(digits, digits + sizeof(digits), value).ptr;
    output.append(digits, end);
}
}

Json detail::hop_json(const model::Topology& topology, const spf::NextHop& hop) {
    return {{"neighbor", topology.scenario.routers.at(hop.neighbor).id},
            {"link", topology.scenario.links.at(hop.link).id}, {"interface", hop.outgoing_interface}};
}

void detail::SnapshotWriter::prepare_route_cache() {
    const auto& scenario = topology_.scenario;
    routers_.reserve(scenario.routers.size());
    for (const auto& router : scenario.routers) { routers_.push_back(Json(router.id).dump()); }
    links_.reserve(scenario.links.size());
    interfaces_.reserve(scenario.links.size());
    for (const auto& link : scenario.links) {
        links_.push_back(Json(link.id).dump());
        interfaces_.push_back({Json(link.interface_a).dump(), Json(link.interface_b).dump()});
    }

    router_order_.resize(routers_.size());
    std::iota(router_order_.begin(), router_order_.end(), model::RouterIndex{0});
    if (!std::ranges::is_sorted(scenario.routers, {}, &model::Router::id)) {
        std::ranges::sort(router_order_, {}, [&](auto index) -> const auto& { return scenario.routers[index].id; });
    }

    std::vector<std::string> prefix_text;
    prefix_text.reserve(scenario.prefixes.size());
    prefixes_.reserve(scenario.prefixes.size());
    for (const auto& prefix : scenario.prefixes) {
        prefix_text.push_back(prefix.network.to_string());
        prefixes_.push_back(Json(prefix_text.back()).dump());
    }
    // Prefix indices follow numeric address order. Canonical rows use lexical
    // prefix order, so compute that rank once for all snapshots.
    std::vector<model::PrefixIndex> order(prefixes_.size());
    std::iota(order.begin(), order.end(), model::PrefixIndex{0});
    std::ranges::sort(order, {}, [&](auto index) -> const auto& { return prefix_text[index]; });
    prefix_rank_.resize(prefixes_.size());
    for (std::size_t rank = 0; rank < order.size(); ++rank) { prefix_rank_[order[rank]] = rank; }
}

Json detail::SnapshotWriter::fields(const spf::PhysicalState& state) const {
    const auto& scenario = topology_.scenario;
    Json routers = Json::array(), links = Json::array();
    for (model::RouterIndex index = 0; index < scenario.routers.size(); ++index) {
        if (state.available_routers[index]) { routers.push_back(scenario.routers[index].id); }
    }
    for (model::LinkIndex index = 0; index < scenario.links.size(); ++index) {
        if (state.administratively_up_links[index]) { links.push_back(scenario.links[index].id); }
    }
    return {{"available_routers", std::move(routers)}, {"administratively_up_links", std::move(links)},
            {"routes", nullptr}};
}

void detail::SnapshotWriter::write_routes(std::string& output, const forwarding::Tables& tables) {
    output.clear();
    if (std::ranges::all_of(tables.routers, [](const auto& entries) { return entries.empty(); })) {
        output = "[]";
        return;
    }
    if (router_order_.empty()) { prepare_route_cache(); }
    const auto& scenario = topology_.scenario;
    output += '[';
    std::vector<const forwarding::Route*> ordered;
    for (const auto source : router_order_) {
        ordered.clear();
        for (const auto& route : tables.routers[source]) { ordered.push_back(&route); }
        std::ranges::sort(ordered, {}, [&](const auto* route) { return prefix_rank_[route->prefix]; });
        for (const auto* route : ordered) {
            if (output.size() > 1) { output += ','; }
            // Emit the same compact, lexically ordered keys as Json::dump().
            output += R"({"distance_to_origin":)";
            append_integer(output, route->distance_to_origin);
            output += R"(,"kind":)";
            output += route->kind == forwarding::RouteKind::connected ? R"("connected")" : R"("ospf")";
            output += R"(,"metric":)";
            append_integer(output, route->metric);
            output += R"(,"next_hops":[)";
            bool first = true;
            for (const auto& hop : *route->next_hops) {
                if (!first) { output += ','; }
                first = false;
                const auto& link = scenario.links.at(hop.link);
                const bool from_a = link.a == source;
                const auto& interface = from_a ? link.interface_a : link.interface_b;
                output += R"({"interface":)";
                if (hop.outgoing_interface == interface) { output += interfaces_[hop.link][from_a ? 0 : 1]; }
                else { output += Json(hop.outgoing_interface).dump(); }
                output += R"(,"link":)";
                output += links_[hop.link];
                output += R"(,"neighbor":)";
                output += routers_.at(hop.neighbor);
                output += '}';
            }
            output += R"(],"origin":)";
            output += routers_[scenario.prefixes[route->prefix].origin];
            output += R"(,"prefix":)";
            output += prefixes_[route->prefix];
            output += R"(,"protocol_cost":)";
            append_integer(output, route->protocol_cost);
            output += R"(,"router":)";
            output += routers_[source];
            output += '}';
        }
    }
    output += ']';
}

std::size_t detail::append_with_array(std::string& output, const Json& document,
                                      std::string_view field, std::string_view array) {
    std::size_t array_offset = 0;
    output += '{';
    for (auto member = document.begin(); member != document.end(); ++member) {
        if (member != document.begin()) { output += ','; }
        output += Json(member.key()).dump();
        output += ':';
        if (member.key() == field) {
            array_offset = output.size();
            output += array;
        }
        else { output += member.value().dump(); }
    }
    output += '}';
    return array_offset;
}

std::string baseline_json(const input::LoadedScenario& loaded, const spf::PhysicalState& state,
                          const forwarding::Tables& tables) {
    const auto& scenario = loaded.topology.scenario;
    if (tables.routers.size() != scenario.routers.size() ||
        state.available_routers.size() != scenario.routers.size() ||
        state.administratively_up_links.size() != scenario.links.size()) {
        throw std::invalid_argument("baseline table or state dimensions do not match topology");
    }
    detail::SnapshotWriter writer(loaded.topology);
    auto document = writer.fields(state);
    document.update(Json{{"schema_version", 1}, {"model", model_id}, {"kind", "baseline_routes"},
        {"scenario_sha256", loaded.scenario_sha256}, {"route_entries", tables.route_entries},
        {"next_hop_references", tables.next_hop_references}});
    std::string routes;
    writer.write_routes(routes, tables);
    std::string output;
    detail::append_with_array(output, document, "routes", routes);
    return output;
}
}
