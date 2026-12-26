#include "simulation_history.hpp"
#include "result_document.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <stdexcept>

namespace routeproof::output::detail {
using Json = nlohmann::json;

const char* name(Outcome outcome) {
    switch (outcome) {
        case Outcome::pass: return "pass";
        case Outcome::fail: return "fail";
        case Outcome::incomplete: return "incomplete";
    }
    throw std::logic_error("unknown assertion outcome");
}
const char* name(Scope scope) {
    switch (scope) {
        case Scope::none: return "none";
        case Scope::baseline: return "baseline";
        case Scope::network: return "network";
        case Scope::source_outage: return "source_outage";
        case Scope::destination_outage: return "destination_outage";
    }
    throw std::logic_error("unknown failure scope");
}

namespace {
Json finding_json(const input::LoadedScenario& loaded, const engine::Snapshot& snapshot,
                  const std::string& hash, const model::ReachabilityAssertion& assertion,
                  const analysis::Finding& finding, bool sweep) {
    const auto& topology = loaded.topology;
    const auto& scenario = topology.scenario;
    Json path = Json::array();
    for (const auto& step : finding.path) {
        const auto* route = forwarding::lookup(snapshot.tables, step.router, assertion.destination_prefix);
        Json decision = route ? Json{{"kind", route->kind == forwarding::RouteKind::connected ? "connected" : "ospf"},
                                     {"metric", route->metric}} : Json{{"kind", "absent"}};
        // Malformed out-of-domain hops are library-only incomplete findings.
        Json hop = step.hop && step.hop->neighbor < scenario.routers.size() && step.hop->link < scenario.links.size()
            ? detail::hop_json(topology, *step.hop) : Json{{"action", finding.kind}};
        path.push_back(Json{{"router", scenario.routers[step.router].id},
                            {"next_hop", std::move(hop)}, {"route_decision", std::move(decision)}});
    }
    Json result{{"assertion_id", assertion.id}, {"kind", finding.kind},
        {"source", scenario.routers[assertion.source].id}, {"destination", assertion.destination.to_string()},
        {"destination_prefix", scenario.prefixes[assertion.destination_prefix].network.to_string()},
        {"destination_origin", scenario.routers[scenario.prefixes[assertion.destination_prefix].origin].id},
        {"ecmp_quantifier", "all"}, {"event_id", snapshot.event ? Json(snapshot.event->id) : Json(nullptr)},
        {"sequence", snapshot.event ? Json(snapshot.event->sequence) : Json(nullptr)},
        {"scenario_sha256", loaded.scenario_sha256}, {"snapshot_sha256", hash}, {"path", std::move(path)},
        {"message", "Universal ECMP delivery failed: " + finding.terminal_reason},
        {"terminal_reason", finding.terminal_reason},
        {"reproduction_argv", Json::array({"routeproof", sweep ? "n-1" : "simulate", "<scenario>", "--out", "<output>"})}};
    if (finding.cycle_entry) { result["cycle_entry"] = *finding.cycle_entry; }
    if (finding.kind == "no_route") {
        const auto origin = scenario.prefixes[assertion.destination_prefix].origin;
        if (std::find(finding.component.begin(), finding.component.end(), origin) == finding.component.end()) {
            result["unreachable_origin"] = scenario.routers[origin].id;
        } else {
            result["message"] = "Forwarding action missing within a physically connected component";
        }
        result["reachable_component"] = Json::array(); result["frontier"] = Json::array();
        for (const auto router : finding.component) { result["reachable_component"].push_back(scenario.routers[router].id); }
        for (const auto& frontier : finding.frontier) {
            result["frontier"].push_back(Json{{"kind", "link"}, {"link", scenario.links[frontier.link].id},
                {"state", frontier.administratively_down ? "administratively_down" : "endpoint_unavailable"}});
        }
        for (const auto router : finding.unavailable_boundary_routers) {
            result["frontier"].push_back(Json{{"kind", "router"}, {"router", scenario.routers[router].id}, {"state", "unavailable"}});
        }
    }
    return result;
}

// The digest projection omits result_sha256. Remember its position in the
// sorted object while encoding, so publication never searches witness text.
std::size_t append_finding(std::string& output, const Json& finding) {
    output += '{';
    std::size_t offset = 0;
    for (auto member = finding.begin(); member != finding.end(); ++member) {
        if (member != finding.begin()) { output += ','; }
        if (!offset && member.key() > "result_sha256") { offset = output.size(); }
        output += Json(member.key()).dump();
        output += ':';
        output += member.value().dump();
    }
    output += '}';
    return offset; // scenario_sha256 always follows result_sha256
}

// Split at the two retained arrays so the digest can consume both in place.
struct ResultFields {
    std::string before = "{", between, after;
    explicit ResultFields(const Json& result) {
        auto* part = &before;
        for (auto member = result.begin(); member != result.end(); ++member) {
            const auto& key = member.key();
            if (member != result.begin()) { *part += ','; }
            *part += Json(key).dump();
            *part += ':';
            if (key == "assertions") { part = &between; }
            else if (key == "snapshots") { part = &after; }
            else { *part += member.value().dump(); }
        }
        after += '}';
    }
};
}

std::size_t SimulationHistory::begin(const engine::Snapshot& snapshot, const std::string& id) {
    // Replay reuses the last physical state on a no-op. Only the event
    // identity changes, but every occurrence is still charged in full.
    if (!snapshot.event || snapshot.applied) {
        snapshot_ = writer_.fields(snapshot.state);
        writer_.write_routes(routes_, snapshot.tables);
        hash_ = digest_with_array(snapshot_, "routes", routes_, fields_);
    }
    id_ = id;
    snapshot_["id"] = id;
    snapshot_["sha256"] = hash_;
    snapshot_["sequence"] = snapshot.event ? Json(snapshot.event->sequence) : Json(nullptr);
    snapshot_["event_id"] = snapshot.event ? Json(snapshot.event->id) : Json(nullptr);
    fields_.clear();
    route_offset_ = append_with_array(fields_, snapshot_, "routes", {});
    return fields_.size() + routes_.size();
}

std::size_t SimulationHistory::append(const engine::Snapshot& snapshot,
                                      const model::ReachabilityAssertion& assertion,
                                      const AssertionResult& result) {
    if (assertions_.size() > 1) { assertions_ += ','; }
    const auto start = assertions_.size();
    // Same sorted keys as Json::dump(). Use the JSON encoder for input text.
    assertions_ += R"({"assertion_id":)";
    assertions_ += Json(assertion.id).dump();
    if (sweep_) {
        assertions_ += R"(,"failure_scope":")";
        assertions_ += name(result.scope);
        assertions_ += '"';
    }
    assertions_ += R"(,"findings":[)";
    if (result.finding) {
        const auto finding = finding_json(loaded_, snapshot, hash_, assertion, *result.finding, sweep_);
        finding_offsets_.push_back(append_finding(assertions_, finding));
    }
    assertions_ += R"(],"snapshot_id":")";
    assertions_ += id_;
    assertions_ += R"(","snapshot_sha256":")";
    assertions_ += hash_;
    assertions_ += R"(","status":")";
    assertions_ += name(result.outcome);
    assertions_ += R"("})";
    return assertions_.size() - start;
}

void SimulationHistory::commit() {
    if (snapshots_.size() > 1) { snapshots_ += ','; }
    snapshots_.append(fields_, 0, route_offset_);
    snapshots_ += routes_;
    snapshots_.append(fields_, route_offset_);
    snapshot_end_ = snapshots_.size();
    assertion_end_ = assertions_.size();
    finding_count_ = finding_offsets_.size();
}

SimulationOutput SimulationHistory::finish(Json& result, SimulationSummary summary) {
    snapshots_.resize(snapshot_end_);
    assertions_.resize(assertion_end_);
    finding_offsets_.resize(finding_count_);
    snapshots_ += ']';
    assertions_ += ']';
    result["status"] = summary.status;
    {
        const ResultFields fields(result);
        summary.canonical_sha256 = routeproof::detail::sha256_hex(
            {fields.before, assertions_, fields.between, snapshots_, fields.after});
    }
    result["canonical_sha256"] = summary.canonical_sha256;
    const ResultFields fields(result);
    const auto stamp = R"("result_sha256":")" + summary.canonical_sha256 + R"(",)";
    std::string prefix;
    prefix.reserve(fields.before.size() + assertions_.size() + finding_offsets_.size() * stamp.size()
                   + fields.between.size());
    prefix += fields.before;
    std::size_t start = 0;
    for (const auto offset : finding_offsets_) {
        prefix.append(assertions_, start, offset - start);
        prefix += stamp;
        start = offset;
    }
    prefix.append(assertions_, start);
    prefix += fields.between;
    // Reuse the snapshot buffer instead of copying the entire route history.
    std::string{}.swap(assertions_);
    snapshots_.insert(0, prefix);
    snapshots_ += fields.after;
    return {std::move(snapshots_), status_code(summary.status), std::move(summary)};
}
}
