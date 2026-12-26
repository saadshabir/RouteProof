#include "routeproof/output/simulation.hpp"
#include "simulation_history.hpp"
#include "result_document.hpp"
#include "sha256.hpp"
#include "routeproof/engine/replay.hpp"
#include "routeproof/version.hpp"
#include "routeproof/bench/measurement.hpp"
#include <chrono>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <map>
#include <sstream>
#include <vector>

namespace routeproof::output {
namespace {
using Json = nlohmann::json;
using routeproof::detail::sha256_hex;
using detail::digest;
using detail::AssertionResult;
using detail::Outcome;
using detail::Scope;
using Clock = std::chrono::steady_clock;

// Result files are untrusted even when their unkeyed digests match. JSON's
// default UTF-8 output leaves C1 terminal controls and bidi overrides intact.
std::string display_json(const Json& value) { return value.dump(-1, ' ', true); }
void charge(std::size_t& used, std::size_t count, std::size_t limit, const char* message) {
    if (used > limit || count > limit - used) { throw spf::ResourceLimit(message); }
    used += count;
}
Json resilience_plan(const model::Scenario& scenario, std::size_t requested_cases) {
    Json excluded = Json::array();
    for (const auto& link : scenario.links) {
        if (!scenario.initially_operational(link)) {
            excluded.push_back(Json{{"kind", "link"}, {"target", link.id},
                {"reason", !link.initially_admin_up ? "already_down" : "endpoint_unavailable"}});
        }
    }
    for (const auto& router : scenario.routers) {
        if (!router.initially_available) {
            excluded.push_back(Json{{"kind", "router"}, {"target", router.id}, {"reason", "already_down"}});
        }
    }
    return Json{{"redundancy_definition", "ecmp_first_hops"},
        {"requested_cases", requested_cases}, {"completed_cases", 0},
        {"authored_events_ignored", scenario.events.size()}, {"excluded_components", std::move(excluded)},
        {"baseline_failed_requirements", Json::array()}, {"cases", Json::array()}};
}
Json resilience_case(const model::Scenario& scenario,
                     const engine::Snapshot& snapshot, const std::string& id) {
    const auto& event = *snapshot.event;
    const bool link = event.type == model::EventType::link_down;
    return Json{{"snapshot_id", id},
        {"failure", Json{{"kind", link ? "link" : "router"},
            {"target", link ? scenario.links[event.target_index].id : scenario.routers[event.target_index].id}}},
        {"failed_requirements", Json::array()}, {"preexisting_failures", Json::array()},
        {"endpoint_outages", Json::array()}, {"unreachable_routes", Json::array()},
        {"redundancy_reductions", Json::array()}};
}
void route_impacts(const model::Scenario& scenario, const forwarding::Tables& baseline,
                   const engine::Snapshot& snapshot, Json& result, SimulationSummary& summary) {
    for (model::RouterIndex source = 0; source < baseline.routers.size(); ++source) {
        if (!snapshot.state.available_routers[source]) { continue; }
        for (const auto& route : baseline.routers[source]) {
            const auto& prefix = scenario.prefixes[route.prefix];
            if (!snapshot.state.available_routers[prefix.origin]) { continue; }
            const auto* remaining = forwarding::lookup(snapshot.tables, source, route.prefix);
            const auto before = route.next_hops->size();
            const auto after = remaining ? remaining->next_hops->size() : 0;
            if (remaining && (before <= 1 || after >= before)) { continue; }
            Json identity{{"source", scenario.routers[source].id}, {"prefix", prefix.network.to_string()},
                          {"origin", scenario.routers[prefix.origin].id}};
            if (!remaining) { result["unreachable_routes"].push_back(identity); }
            if (before > 1 && after < before) {
                ++summary.redundancy_reductions;
                identity.update(Json{{"baseline_next_hops", before}, {"remaining_next_hops", after},
                    {"redundancy_lost", after < 2}, {"reachable", remaining != nullptr}});
                result["redundancy_reductions"].push_back(std::move(identity));
            }
        }
    }
}

Json result_header(const input::LoadedScenario& loaded) {
    Json result{{"schema_version", 1}, {"model", model_id}, {"scenario_name", loaded.topology.scenario.name},
        {"scenario_sha256", loaded.scenario_sha256}, {"events_sha256", loaded.events_sha256},
        {"assertions_sha256", loaded.assertions_sha256}, {"status", "pass"},
        {"events", Json::array()}, {"snapshots", Json::array()}, {"assertions", Json::array()}};
    if (loaded.events_sha256.empty() || loaded.assertions_sha256.empty() ||
        loaded.digest_source_sha256 != sha256_hex({loaded.normalized_json})) {
        // The normalized document can be replaced after loading.
        const auto normalized = Json::parse(loaded.normalized_json);
        result["events_sha256"] = digest(normalized.at("events"));
        result["assertions_sha256"] = digest(normalized.at("assertions"));
    }
    return result;
}

Json event_json(const engine::Snapshot& snapshot, const std::string& hash) {
    if (!snapshot.event) { return nullptr; }
    const auto& value = *snapshot.event;
    return Json{{"id", value.id}, {"sequence", value.sequence}, {"at_ns", value.at_ns},
        {"type", model::event_type_name(value.type)}, {"disposition", snapshot.applied ? "applied" : "noop"},
        {"snapshot_sha256", hash}, {"route_entries", snapshot.tables.route_entries},
        {"next_hop_references", snapshot.tables.next_hop_references}};
}

struct Budget {
    const SimulationLimits& limits;
    std::size_t bytes;
    std::size_t analyses{}, vertices{}, edges{}, routes{}, hops{};

    void preflight(std::size_t events, std::size_t assertions) const {
        if (events >= limits.max_snapshots) { throw spf::ResourceLimit("snapshot budget exceeded"); }
        // Every snapshot (including each no-op) evaluates every assertion.
        if (assertions && events + 1 > limits.max_assertion_evaluations / assertions) {
            throw spf::ResourceLimit("assertion evaluation budget exceeded");
        }
    }
    void retain(const forwarding::Tables& tables) {
        charge(routes, tables.route_entries, limits.max_retained_routes, "retained route budget exceeded");
        charge(hops, tables.next_hop_references, limits.max_retained_next_hops, "retained next-hop budget exceeded");
    }
    void destination(const forwarding::Tables& tables) {
        charge(analyses, 1, limits.max_destination_analyses, "destination analysis budget exceeded");
        charge(vertices, tables.routers.size(), limits.max_analyzed_vertices, "analyzed vertex budget exceeded");
        // The per-graph check also applies its exact destination-specific cap.
        charge(edges, tables.next_hop_references, limits.max_analyzed_edges, "analyzed edge budget exceeded");
    }
    // Preserve the v1 allowances for structure and the digests added at publication.
    void output(std::size_t size) {
        charge(bytes, size, limits.max_output_bytes, "canonical output byte budget exceeded");
    }
};

Scope failure_scope(const model::Scenario& scenario, const model::Event* event,
                    const model::ReachabilityAssertion& assertion, const analysis::Finding& finding,
                    bool preexisting) {
    if (!event) { return Scope::baseline; }
    if (event->type == model::EventType::router_down) {
        if (event->target_index == assertion.source) { return Scope::source_outage; }
        if (finding.kind == "destination_down" &&
            event->target_index == scenario.prefixes[assertion.destination_prefix].origin) {
            return Scope::destination_outage;
        }
    }
    return preexisting ? Scope::baseline : Scope::network;
}

using Analyses = std::map<model::PrefixIndex, analysis::DestinationAnalysis>;
AssertionResult evaluate(const model::Topology& topology, const engine::Snapshot& snapshot,
                         const model::ReachabilityAssertion& assertion, Analyses& cache, Budget& budget,
                         bool sweep, bool preexisting) {
    const auto prefix = assertion.destination_prefix;
    auto graph = cache.find(prefix);
    if (graph == cache.end()) {
        budget.destination(snapshot.tables);
        graph = cache.try_emplace(prefix, topology, snapshot.state, snapshot.tables, prefix, budget.limits.analysis).first;
    }
    auto finding = graph->second.check(assertion.source);
    if (!finding) { return {Outcome::pass, Scope::none, {}}; }
    analysis::validate_witness(topology, snapshot.state, snapshot.tables, prefix, assertion.source, *finding);
    const auto outcome = finding->kind == "incomplete" ? Outcome::incomplete : Outcome::fail;
    const auto scope = sweep ? failure_scope(topology.scenario, snapshot.event, assertion, *finding, preexisting)
                             : Scope::none;
    return {outcome, scope, std::move(finding)};
}

// A candidate owns all summary changes until every charge succeeds.
struct Candidate {
    SimulationSummary summary;
    Outcome status;
    Json resilience;

    void account(const AssertionResult& check, const std::string& id, bool baseline) {
        switch (check.scope) {
            // Endpoint outages are recorded but do not fail the sweep.
            case Scope::source_outage:
            case Scope::destination_outage:
                ++summary.endpoint_outages;
                resilience["endpoint_outages"].push_back(Json{{"assertion_id", id}, {"kind", name(check.scope)}});
                return;
            case Scope::network:
                ++summary.network_requirement_failures;
                resilience["failed_requirements"].push_back(id);
                break;
            case Scope::baseline:
                if (baseline) {
                    ++summary.baseline_requirement_failures;
                    resilience.push_back(id);
                } else {
                    resilience["preexisting_failures"].push_back(id);
                }
                break;
            case Scope::none: break;
        }
        status = std::max(status, check.outcome);
    }

    void publish(Json& result, const engine::Snapshot& snapshot, Json event, bool sweep) {
        if (snapshot.event) {
            result["events"].push_back(std::move(event));
            if (snapshot.applied) { ++summary.applied_events; }
            else { ++summary.noop_events; }
            if (sweep) {
                result["resilience"]["cases"].push_back(std::move(resilience));
                result["resilience"]["completed_cases"] = summary.applied_events;
            }
        } else if (sweep) {
            result["resilience"]["baseline_failed_requirements"] = std::move(resilience);
        }
        ++summary.completed_snapshots;
    }
};

void record_tables(SnapshotSample& sample, const engine::Snapshot& snapshot) {
    sample.applied = snapshot.applied;
    sample.route_entries = snapshot.tables.route_entries;
    sample.next_hop_references = snapshot.tables.next_hop_references;
    for (const auto& table : snapshot.tables.routers) {
        for (const auto& route : table) { sample.max_ecmp_width = std::max(sample.max_ecmp_width, route.next_hops->size()); }
    }
    sample.available_routers = std::count(snapshot.state.available_routers.begin(), snapshot.state.available_routers.end(), true);
}

SimulationOutput simulate_impl(const input::LoadedScenario& loaded, const SimulationLimits& limits,
                              SimulationMetrics* metrics, bool sweep) {
    const auto& topology = loaded.topology;
    const auto& scenario = topology.scenario;
    const auto count = sweep ? engine::single_failure_count(topology) : scenario.events.size();
    if (metrics) { *metrics = {}; }
    auto result = result_header(loaded);
    SimulationSummary summary;
    Outcome status = Outcome::pass;
    if (sweep) {
        result["analysis_mode"] = "n-1";
        result["resilience"] = resilience_plan(scenario, count);
        summary.analysis_mode = "n-1";
        summary.requested_cases = count;
    }
    Budget budget{limits, result.dump().size() + 512};
    detail::SimulationHistory history(loaded, sweep);
    try {
        budget.preflight(count, scenario.assertions.size());
        // single_failures retains the baseline tables throughout the sweep.
        const forwarding::Tables* baseline = nullptr;
        std::vector<bool> preexisting(sweep ? scenario.assertions.size() : 0);
        Clock::time_point start;
        const auto run = sweep ? engine::single_failures : engine::replay;
        run(topology, [&](const engine::Snapshot& snapshot) {
            SnapshotSample sample;
            if (metrics) {
                sample.processing_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
            }
            budget.retain(snapshot.tables);
            const auto id = snapshot.event ? "event-" + std::to_string(snapshot.event->sequence) : "baseline";
            budget.output(history.begin(snapshot, id) + 256);

            Candidate next{summary, status, {}};
            if (sweep) {
                next.resilience = snapshot.event ? resilience_case(scenario, snapshot, id) : Json::array();
                if (!snapshot.event) { baseline = &snapshot.tables; }
            }
            Analyses cache;
            for (std::size_t i = 0; i < scenario.assertions.size(); ++i) {
                const auto& assertion = scenario.assertions[i];
                const auto analysis_start = metrics ? Clock::now() : Clock::time_point{};
                const auto check = evaluate(topology, snapshot, assertion, cache, budget, sweep, sweep && preexisting[i]);
                if (metrics) {
                    sample.processing_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - analysis_start).count();
                    ++sample.assertion_evaluations;
                    sample.failed_assertions += check.outcome == Outcome::fail;
                    sample.incomplete_assertions += check.outcome == Outcome::incomplete;
                }
                if (sweep && !snapshot.event) { preexisting[i] = check.scope == Scope::baseline; }
                next.account(check, assertion.id, !snapshot.event);
                budget.output(history.append(snapshot, assertion, check) + 128 + (check.finding ? 128 : 0));
            }
            if (sweep) {
                if (snapshot.event) { route_impacts(scenario, *baseline, snapshot, next.resilience, next.summary); }
                budget.output(next.resilience.dump().size() + (snapshot.event ? 128 : 0));
            }
            auto event = event_json(snapshot, history.snapshot_hash());
            budget.output(event.dump().size()); // Includes the baseline null.
            if (metrics) {
                sample.id = id;
                record_tables(sample, snapshot);
                sample.destination_analyses = cache.size();
                sample.retained_snapshots = summary.completed_snapshots;
                sample.steady_rss_bytes = bench::steady_rss_bytes();
            }

            // All checks and charges succeeded. Publish the entire candidate.
            history.commit();
            next.publish(result, snapshot, std::move(event), sweep);
            summary = std::move(next.summary);
            status = next.status;
            if (metrics) {
                metrics->core_processing_ns += sample.processing_ns;
                metrics->snapshots.push_back(std::move(sample));
            }
        }, limits.routing, metrics ? engine::BeforeSnapshot([&] { start = Clock::now(); }) : engine::BeforeSnapshot{});
    } catch (const std::exception& error) {
        status = Outcome::incomplete;
        result["incomplete_reason"] = error.what();
    }
    if (status == Outcome::incomplete) {
        if (!result.contains("incomplete_reason")) { result["incomplete_reason"] = "incomplete reachability analysis"; }
        result["completed_snapshots"] = summary.completed_snapshots;
        result["requested_snapshots"] = count + 1;
    }
    summary.status = name(status);
    return history.finish(result, std::move(summary));
}
}
SimulationOutput simulate(const input::LoadedScenario& loaded, const SimulationLimits& limits,
                          SimulationMetrics* metrics) {
    return simulate_impl(loaded, limits, metrics, false);
}
SimulationOutput n_minus_one(const input::LoadedScenario& loaded, const SimulationLimits& limits) {
    return simulate_impl(loaded, limits, nullptr, true);
}
std::string run_manifest(const input::LoadedScenario& loaded, const SimulationOutput& output,
                         const std::filesystem::path& source, const std::int64_t simulation_ns) {
    const auto& summary = output.summary;
    Json result{{"schema_version",1}, {"model",model_id}, {"version",version}, {"compiler",__VERSION__},
        {"scenario_sha256",loaded.scenario_sha256}, {"result_sha256",summary.canonical_sha256},
        {"source_path",source.string()}, {"simulation_ns",simulation_ns},
        {"status",summary.status}, {"completed_snapshots",summary.completed_snapshots},
        {"applied_events",summary.applied_events}, {"noop_events",summary.noop_events},
        {"measurement_boundary","replay, routing, analysis, witness validation, canonical serialization; excludes parsing and file writes"}};
    if (!summary.analysis_mode.empty()) { result["analysis_mode"] = summary.analysis_mode; }
    return result.dump();
}
SimulationOutput explain(const std::filesystem::path& file, const std::string& assertion) {
    const auto run = detail::read_result(file);
    const auto& result = run.document;
    const auto exit_code = detail::status_code(result.at("status").get<std::string>());
    try {
        std::ostringstream output;
        bool found = false;
        for (const auto& record : result.at("assertions")) {
            if (record.at("assertion_id") != assertion) { continue; }
            found = true;
            output << display_json(record.at("snapshot_id")) << ": " << record.at("status").get<std::string>();
            if (record.contains("failure_scope")) { output << " (" << display_json(record.at("failure_scope")) << ')'; }
            output << '\n';
            for (const auto& finding : record.at("findings")) {
                output << "  " << display_json(finding.at("kind")) << ": " << display_json(finding.at("source"))
                       << " -> " << display_json(finding.at("destination")) << " (all ECMP branches required)\n";
                output << "  path: ";
                for (const auto& step : finding.at("path")) {
                    output << display_json(step.at("router"));
                    const auto& hop = step.at("next_hop");
                    if (hop.contains("link")) { output << " --" << display_json(hop.at("interface")) << "--> "; }
                    else { output << " [" << display_json(hop.at("action")) << "]"; }
                }
                output << '\n';
                if (finding.contains("reachable_component")) {
                    output << "  component: " << display_json(finding.at("reachable_component"))
                           << "; origin: " << display_json(finding.at("destination_origin"))
                           << "; frontier: " << display_json(finding.at("frontier")) << '\n';
                }
                if (finding.contains("cycle_entry")) { output << "  cycle enters at step " << display_json(finding.at("cycle_entry")) << '\n'; }
            }
        }
        if (!found && result.at("status") != "incomplete") { throw input::InputError("unknown assertion in result"); }
        if (result.contains("incomplete_reason")) { output << "incomplete: " << display_json(result.at("incomplete_reason")) << '\n'; }
        return {output.str(), exit_code, {}};
    } catch (const Json::exception& error) {
        throw input::InputError(std::string("invalid result JSON: ") + error.what());
    }
}
}
