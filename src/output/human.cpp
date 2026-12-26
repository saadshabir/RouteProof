#include "routeproof/output/human.hpp"
#include "result_document.hpp"
#include "routeproof/forwarding/table.hpp"
#include "routeproof/input/scenario_loader.hpp"

#include <algorithm>
#include <map>
#include <sstream>

namespace routeproof::output {
namespace {
using Json = nlohmann::json;
using Text = std::string_view;
using detail::ResultDocument;
using detail::array;
using detail::field;

// Keep ordinary IDs, addresses and interfaces readable. Never trust strings
// from a saved result to be safe terminal text, even after digest validation.
std::string label(Text value) {
    constexpr Text safe = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-@/";
    if (!value.empty() && value.find_first_not_of(safe) == Text::npos) { return std::string(value); }
    std::string escaped;
    for (char c : Json(value).dump(-1, ' ', true)) {
        if (c == '\x7f') { escaped += "\\u007f"; }
        else { escaped += c; }
    }
    return escaped;
}

std::string change(const ResultDocument& run, std::size_t index) {
    const auto& snapshot = run.snapshots[index];
    if (!index) { return "baseline"; }
    const auto& event = run.document.at("events").at(index - 1);
    const auto type = field(event, "type");
    auto text = label(field(*snapshot.document, "id")) + "  ";
    if (snapshot.changed_component.empty()) {
        text += label(type) + " (no-op)";
    } else {
        text += type.starts_with("link") ? "link " : "router ";
        text += label(snapshot.changed_component);
        text += type.ends_with("_down") ? " down" : " up";
    }
    return text + " [" + label(field(event, "id")) + "]";
}

Text category(const Json& record, std::size_t index) {
    if (record.at("status") == "incomplete") { return "incomplete"; }
    if (!index) { return "baseline failure"; }
    if (record.contains("failure_scope")) {
        const auto scope = field(record, "failure_scope");
        if (scope == "baseline") { return "preexisting failure"; }
        if (scope == "source_outage") { return "source outage (excluded)"; }
        if (scope == "destination_outage") { return "destination outage (excluded)"; }
    } else {
        const auto kind = field(record.at("findings").front(), "kind");
        if (kind == "source_down") { return "source outage"; }
        if (kind == "destination_down") { return "destination outage"; }
    }
    return "network failure";
}

void route_at(std::ostream& out, const detail::Snapshot& snapshot, const Json& finding) {
    out << "  " << label(field(*snapshot.document, "id")) << " route";
    const auto* route = snapshot.find_route({field(finding, "source"), field(finding, "destination_prefix")});
    if (!route) { out << " absent\n"; return; }
    out << "  " << label(field(*route, "kind")) << ", metric "
        << route->at("metric").get_ref<const Json::number_unsigned_t&>();
    for (const auto& hop : array(*route, "next_hops")) {
        out << "\n    via " << label(field(hop, "neighbor")) << " on " << label(field(hop, "interface"));
    }
    out << '\n';
}

void partition(std::ostream& out, const ResultDocument& run, std::size_t index, const Json& finding) {
    out << (finding.contains("unreachable_origin") ? "  Origin outside the source component"
                                                  : "  Missing route inside the source component");
    out << "\n  Source component";
    for (const auto& id : array(finding, "reachable_component")) {
        out << ' ' << label(id.get_ref<const std::string&>());
    }
    out << "\n  Observed boundary\n";
    // Only applied changes establish when a component went down. Independent
    // failures never inherit the state of a preceding case.
    std::map<std::pair<Text, Text>, Text> down;
    const auto start = run.document.contains("resilience") && index ? index : 1;
    for (std::size_t i = start; i <= index; ++i) {
        const auto target = run.snapshots[i].changed_component;
        if (target.empty()) { continue; }
        const auto type = field(run.document.at("events").at(i - 1), "type");
        const auto key = std::pair{type.substr(0, type.find('_')), target};
        if (type.ends_with("_down")) { down[key] = field(*run.snapshots[i].document, "id"); }
        else { down.erase(key); }
    }
    for (const auto& item : array(finding, "frontier")) {
        const auto kind = field(item, "kind");
        const auto id = field(item, kind == "link" ? "link" : "router");
        out << "    " << kind << ' ' << label(id);
        if (item.at("state") == "endpoint_unavailable") {
            out << " blocked by an unavailable endpoint";
        } else {
            const auto it = down.find({kind, id});
            out << " down since " << (it == down.end() ? "baseline" : label(it->second));
        }
        out << '\n';
    }
    if (finding.at("frontier").empty()) { out << "    No boundary components recorded\n"; }
}

void diagnosis(std::ostream& out, const ResultDocument& run, std::size_t index, const Json& record) {
    const auto& finding = record.at("findings").front();
    const auto& snapshot = *run.snapshots[index].document;
    const auto& available = snapshot.at("available_routers");
    const auto endpoint = [&](const char* key) {
        return std::find(available.begin(), available.end(), finding.at(key)) != available.end() ? "up" : "down";
    };
    out << "\n" << change(run, index) << "  " << category(record, index)
        << " (" << field(finding, "kind") << ")\n"
        << "  Requirement " << label(field(record, "assertion_id")) << "  "
        << label(field(finding, "source")) << " (" << endpoint("source") << ") -> "
        << label(field(finding, "destination")) << " in " << label(field(finding, "destination_prefix"))
        << " on " << label(field(finding, "destination_origin")) << " (" << endpoint("destination_origin") << ")\n";
    route_at(out, run.snapshots.front(), finding);
    if (index > 1 && !run.document.contains("resilience")) {
        route_at(out, run.snapshots[index - 1], finding);
    }
    if (index) { route_at(out, run.snapshots[index], finding); }
    if (finding.at("path").size() > 1 || !finding.contains("reachable_component")) {
        out << "  Witness";
        for (const auto& step : array(finding, "path")) {
            out << ' ' << label(field(step, "router"));
            const auto& hop = step.at("next_hop");
            if (hop.contains("interface")) { out << " via " << label(field(hop, "interface")); }
        }
        out << " (" << field(finding, "kind") << ")\n";
    }
    if (finding.contains("reachable_component")) { partition(out, run, index, finding); }
}

void sweep_counts(std::ostream& out, const ResultDocument& run) {
    const auto& plan = run.document.at("resilience");
    std::size_t baseline = 0, network = 0, endpoints = 0, incomplete = 0, reductions = 0;
    // The v1 scope lists also contain incomplete checks. Only a failed
    // evaluation confirms an outage, and a baseline failure counts once.
    for (const auto& record : run.document.at("assertions")) {
        const auto status = field(record, "status");
        if (status == "incomplete") { ++incomplete; continue; }
        if (status != "fail") { continue; }
        const auto scope = field(record, "failure_scope");
        if (scope == "network") { ++network; }
        else if (scope == "source_outage" || scope == "destination_outage") { ++endpoints; }
        else if (record.at("snapshot_id") == "baseline") { ++baseline; }
    }
    for (const auto& entry : plan.at("cases")) {
        reductions += array(entry, "redundancy_reductions").size();
    }
    out << "Independent failures " << plan.at("completed_cases") << '/' << plan.at("requested_cases")
        << "  Skipped components " << array(plan, "excluded_components").size() << '\n'
        << "Baseline failures " << baseline << "  Network failures " << network
        << "  Endpoint outages " << endpoints << " (excluded)\n";
    if (incomplete) { out << "Incomplete evaluations " << incomplete << '\n'; }
    out << "ECMP first-hop reductions " << reductions << " across routes with surviving endpoints\n";
}

void first_issue(std::ostream& out, const ResultDocument& run) {
    // The plan can test an endpoint before the first network failure.
    // Only lead with an excluded outage if there is no other issue.
    const Json* endpoint = nullptr;
    std::size_t endpoint_index = 0;
    for (std::size_t i = 0; i < run.snapshots.size(); ++i) {
        for (const auto& [id, record] : run.snapshots[i].assertions) {
            if (record->at("status") == "pass") { continue; }
            const auto scope = record->contains("failure_scope") ? field(*record, "failure_scope") : Text{};
            if (scope == "source_outage" || scope == "destination_outage") {
                if (!endpoint) { endpoint = record; endpoint_index = i; }
                continue;
            }
            out << (record->at("status") == "fail" ? "\nFirst requirement failure" : "\nFirst incomplete check");
            diagnosis(out, run, i, *record);
            return;
        }
    }
    if (endpoint) {
        out << "\nFirst excluded endpoint outage";
        diagnosis(out, run, endpoint_index, *endpoint);
    } else { out << "All retained checks passed.\n"; }
}

void timeline(std::ostream& out, const ResultDocument& run) {
    const bool sweep = run.document.contains("resilience");
    out << (sweep ? "\nIndependent cases vs baseline (route losses exclude endpoint outages)\n"
                  : "\nReplay in event order\n");
    for (std::size_t i = 0; i < run.snapshots.size(); ++i) {
        const auto& snapshot = run.snapshots[i];
        out << change(run, i);
        bool passing = !snapshot.assertions.empty();
        for (const auto& [id, record] : snapshot.assertions) {
            if (record->at("status") == "pass") { continue; }
            passing = false;
            out << "  " << category(*record, i) << " " << label(id);
        }
        if (passing) { out << "  pass"; }
        if (!sweep) { out << "  routes " << snapshot.routes.size(); }
        else if (i) {
            const auto& entry = run.document.at("resilience").at("cases").at(i - 1);
            const auto lost = array(entry, "unreachable_routes").size();
            const auto reduced = entry.at("redundancy_reductions").size();
            if (lost) { out << "  routes lost " << lost; }
            if (reduced) { out << "  ECMP reductions " << reduced; }
        }
        out << '\n';
    }
}

TextReport report(const ResultDocument& run, ReportView view) {
    const bool sweep = run.document.contains("resilience");
    const auto status = field(run.document, "status");
    const auto completed = run.snapshots.size();
    const auto requested = run.incomplete() ? run.document.at("requested_snapshots").get<std::size_t>() : completed;
    std::ostringstream out;
    out << (sweep ? "N-1" : "Replay") << "  " << status << "  " << completed << '/' << requested
        << " snapshots  " << label(field(run.document, "scenario_name")) << '\n';
    if (run.incomplete()) { out << "Incomplete  " << label(field(run.document, "incomplete_reason")) << '\n'; }
    if (!completed) {
        out << "Requirements unknown. No baseline retained.\n";
        return {out.str(), 3};
    }
    const auto requirements = run.snapshots.front().assertions.size();
    out << "Declared requirements " << requirements << "  Evaluations " << run.document.at("assertions").size() << '\n';
    if (!requirements) { out << "Warning! No reachability requirements were evaluated.\n"; }
    if (sweep) { sweep_counts(out, run); }
    if (requirements) { first_issue(out, run); }
    if (view == ReportView::summary) {
        timeline(out, run);
        return {std::move(out).str(), run.incomplete() ? 3 : 0};
    }
    return {std::move(out).str(), detail::status_code(status)};
}
}  // namespace

TextReport describe_result(const std::filesystem::path& file, ReportView view) {
    try {
        return report(detail::read_result(file), view);
    } catch (const Json::exception& error) {
        throw input::InputError(std::string("invalid result JSON: ") + error.what());
    }
}

std::string describe_route(const model::Topology& topology, Text source, model::IPv4Address destination) {
    const auto& scenario = topology.scenario;
    const auto router = topology.router_index_by_id.find(source);
    if (router == topology.router_index_by_id.end()) { throw input::InputError("unknown source router"); }
    const auto prefix = scenario.prefix_containing(destination);
    if (!prefix) { throw input::InputError("destination outside declared prefixes"); }
    const auto& attachment = scenario.prefixes[*prefix];
    const auto& origin = scenario.routers[attachment.origin];
    const auto from = router->second;
    const auto tables = forwarding::compute(topology, spf::initial_state(topology));
    const auto* route = forwarding::lookup(tables, from, *prefix);
    std::ostringstream out;
    out << "Baseline  " << source << " -> " << destination.to_string() << " in "
        << attachment.network.to_string() << " on " << origin.id << '\n';
    if (!scenario.routers[from].initially_available) { return out.str() + "Source down\n"; }
    if (!origin.initially_available) { return out.str() + "Destination origin down\n"; }
    if (from == attachment.origin) {
        out << "Connected  metric 0, protocol cost " << attachment.stub_cost << '\n';
        return out.str();
    }
    std::vector<bool> selected(scenario.links.size());
    if (route) {
        out << "Distance " << route->distance_to_origin << " + stub " << attachment.stub_cost
            << " = metric " << route->metric << "  Selected interfaces " << route->next_hops->size() << '\n';
        for (const auto& hop : *route->next_hops) { selected[hop.link] = true; }
    } else { out << "No route\n"; }
    for (const auto& arc : topology.adjacency[from]) {
        const auto& link = scenario.links[arc.link];
        const auto* onward = forwarding::lookup(tables, arc.neighbor, *prefix);
        out << (selected[arc.link] ? "  Selected" : "  Unselected") << " via "
            << scenario.routers[arc.neighbor].id << " on " << arc.outgoing_interface
            << "  outbound " << arc.cost << ", reverse " << (link.a == from ? link.cost_ba : link.cost_ab);
        if (!link.initially_admin_up) { out << "  link down"; }
        else if (!scenario.routers[arc.neighbor].initially_available) { out << "  neighbor down"; }
        else if (!onward) { out << "  no onward route"; }
        else {
            const auto cost = arc.cost + onward->distance_to_origin;
            out << "  distance " << arc.cost << " + " << onward->distance_to_origin << " = " << cost;
            if (route && cost > route->distance_to_origin) { out << " (higher cost)"; }
        }
        out << '\n';
    }
    return std::move(out).str();
}
}  // namespace routeproof::output
