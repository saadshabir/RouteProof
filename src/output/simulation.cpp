#include "routeproof/output/simulation.hpp"
#include "baseline_document.hpp"
#include "result_document.hpp"
#include "sha256.hpp"
#include "routeproof/engine/replay.hpp"
#include "routeproof/version.hpp"
#include "routeproof/bench/measurement.hpp"
#include <chrono>
#include <nlohmann/json.hpp>
#include <fstream>
#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string_view>

namespace routeproof::output {
namespace {
using Json = nlohmann::json;
using routeproof::detail::sha256_hex;
std::string digest(const Json& value) { return sha256_hex({value.dump()}); }
std::string digest_with_array(const Json& document, std::string_view field, std::string_view array,
                              std::string& surrounding_fields) {
    surrounding_fields.clear();
    const auto offset = detail::append_with_array(surrounding_fields, document, field, {});
    const std::string_view fields = surrounding_fields;
    return sha256_hex({fields.substr(0, offset), array, fields.substr(offset)});
}
// Result files are untrusted even when their unkeyed digests match. JSON's
// default UTF-8 output leaves C1 terminal controls and bidi overrides intact.
std::string display_json(const Json& value) { return value.dump(-1, ' ', true); }
void charge(std::size_t& used, std::size_t count, std::size_t limit, const char* message) {
    if (used > limit || count > limit - used) { throw spf::ResourceLimit(message); }
    used += count;
}
Json finding_json(const input::LoadedScenario& loaded, const engine::Snapshot& snapshot,
                  const std::string& hash, const model::ReachabilityAssertion& assertion,
                  const analysis::Finding& finding) {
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
        {"reproduction_argv", Json::array({"routeproof", "simulate", "<scenario>", "--out", "<output>"})}};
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
Json resilience_case(const model::Topology& topology, const forwarding::Tables& baseline,
                     const engine::Snapshot& snapshot, const Json& assertions, const std::string& id) {
    const auto& scenario = topology.scenario;
    const auto& event = *snapshot.event;
    const bool link = event.type == model::EventType::link_down;
    Json result{{"snapshot_id", id},
        {"failure", Json{{"kind", link ? "link" : "router"},
            {"target", link ? scenario.links[event.target_index].id : scenario.routers[event.target_index].id}}},
        {"failed_requirements", Json::array()}, {"preexisting_failures", Json::array()},
        {"endpoint_outages", Json::array()}, {"unreachable_routes", Json::array()},
        {"redundancy_reductions", Json::array()}};
    for (const auto& record : assertions) {
        const auto& scope = record.at("failure_scope");
        if (scope == "network") { result["failed_requirements"].push_back(record.at("assertion_id")); }
        else if (scope == "baseline") { result["preexisting_failures"].push_back(record.at("assertion_id")); }
        else if (scope == "source_outage" || scope == "destination_outage") {
            result["endpoint_outages"].push_back(Json{{"assertion_id", record.at("assertion_id")}, {"kind", scope}});
        }
    }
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
                identity.update(Json{{"baseline_next_hops", before}, {"remaining_next_hops", after},
                    {"redundancy_lost", after < 2}, {"reachable", remaining != nullptr}});
                result["redundancy_reductions"].push_back(std::move(identity));
            }
        }
    }
    return result;
}
SimulationOutput simulate_impl(const input::LoadedScenario& loaded, const SimulationLimits& limits,
                              SimulationMetrics* metrics, bool single_failures) {
    using Clock = std::chrono::steady_clock;
    Clock::time_point start;
    SimulationSummary summary;
    if (metrics) { *metrics = {}; }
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
    const auto count = single_failures ? engine::single_failure_count(loaded.topology) : loaded.topology.scenario.events.size();
    if (single_failures) {
        result["analysis_mode"] = "n-1";
        result["resilience"] = resilience_plan(loaded.topology.scenario, count);
        summary.analysis_mode = "n-1";
        summary.requested_cases = count;
    }
    // single_failures retains its baseline for the duration of all callbacks.
    const forwarding::Tables* baseline_tables = nullptr;
    std::set<std::string> baseline_failures;
    std::string snapshot_hash;
    std::string published_snapshots = "[";
    std::size_t published_bytes = published_snapshots.size();
    std::size_t physical_bytes = 0;
    std::size_t evaluations = 0, analyses = 0, vertices = 0, edges = 0, routes = 0, hops = 0, bytes = result.dump().size() + 512;
    try {
        // Preflight the requested coverage rather than run an arbitrarily long
        // trace until its budget is exhausted. Missing coverage stays explicit.
        if (count >= limits.max_snapshots) { throw spf::ResourceLimit("snapshot budget exceeded"); }
        if (!loaded.topology.scenario.assertions.empty() &&
            count + 1 > limits.max_assertion_evaluations / loaded.topology.scenario.assertions.size()) {
            throw spf::ResourceLimit("assertion evaluation budget exceeded");
        }
        detail::SnapshotWriter writer(loaded.topology);
        Json snapshot_document;
        std::string snapshot_routes;
        std::string surrounding_fields;
        const auto run = single_failures ? engine::single_failures : engine::replay;
        run(loaded.topology, [&](const engine::Snapshot& snapshot) {
            SnapshotSample sample;
            if (metrics) {
                sample.processing_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
            }
            charge(routes, snapshot.tables.route_entries, limits.max_retained_routes, "retained route budget exceeded");
            charge(hops, snapshot.tables.next_hop_references, limits.max_retained_next_hops, "retained next-hop budget exceeded");
            // The baseline initializes these values. On a no-op, replay
            // supplies the same physical state and tables as the last snapshot.
            const bool noop = snapshot.event && !snapshot.applied;
            if (!noop) {
                snapshot_document = writer.fields(snapshot.state);
                writer.write_routes(snapshot_routes, snapshot.tables);
                snapshot_hash = digest_with_array(snapshot_document, "routes", snapshot_routes, surrounding_fields);
                physical_bytes = surrounding_fields.size() + snapshot_routes.size();
            }
            const auto id = snapshot.event ? "event-" + std::to_string(snapshot.event->sequence) : "baseline";
            if (metrics) {
                sample.id = id; sample.applied = snapshot.applied;
                sample.route_entries = snapshot.tables.route_entries;
                sample.next_hop_references = snapshot.tables.next_hop_references;
                for (const auto& table : snapshot.tables.routers) {
                    for (const auto& route : table) { sample.max_ecmp_width = std::max(sample.max_ecmp_width, route.next_hops->size()); }
                }
                sample.available_routers = std::count(snapshot.state.available_routers.begin(), snapshot.state.available_routers.end(), true);
            }
            Json identity{{"id", id}, {"sha256", snapshot_hash},
                {"sequence", snapshot.event ? Json(snapshot.event->sequence) : Json(nullptr)},
                {"event_id", snapshot.event ? Json(snapshot.event->id) : Json(nullptr)}};
            // Joining the physical and identity fields replaces two braces
            // with a comma. Charge the full snapshot even on a no-op.
            charge(bytes, physical_bytes + identity.dump().size() - 1 + 256,
                   limits.max_output_bytes, "canonical output byte budget exceeded");
            Json assertions = Json::array();
            Json baseline_failed_requirements = Json::array();
            std::map<model::PrefixIndex, std::unique_ptr<analysis::DestinationAnalysis>> cache;
            std::string status = "pass";
            for (const auto& assertion : loaded.topology.scenario.assertions) {
                const auto analysis_start = metrics ? Clock::now() : Clock::time_point{};
                charge(evaluations, 1, limits.max_assertion_evaluations, "assertion evaluation budget exceeded");
                auto& graph = cache[assertion.destination_prefix];
                if (!graph) {
                    charge(analyses, 1, limits.max_destination_analyses, "destination analysis budget exceeded");
                    charge(vertices, loaded.topology.scenario.routers.size(), limits.max_analyzed_vertices, "analyzed vertex budget exceeded");
                    // Conservative edge charge includes all prefixes; the graph
                    // also enforces its exact per-destination edge budget.
                    charge(edges, snapshot.tables.next_hop_references, limits.max_analyzed_edges, "analyzed edge budget exceeded");
                    graph = std::make_unique<analysis::DestinationAnalysis>(loaded.topology, snapshot.state,
                        snapshot.tables, assertion.destination_prefix, limits.analysis);
                }
                auto finding = graph->check(assertion.source);
                if (finding) {
                    analysis::validate_witness(loaded.topology, snapshot.state, snapshot.tables,
                                              assertion.destination_prefix, assertion.source, *finding);
                }
                if (metrics) {
                    sample.processing_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - analysis_start).count();
                    ++sample.assertion_evaluations;
                    if (finding) {
                        if (finding->kind == "incomplete") { ++sample.incomplete_assertions; }
                        else { ++sample.failed_assertions; }
                    }
                }
                Json record{{"assertion_id", assertion.id}, {"snapshot_id", id}, {"snapshot_sha256", snapshot_hash},
                    {"status", "pass"}, {"findings", Json::array()}};
                std::string_view scope = "none";
                if (finding) {
                    const char* outcome = finding->kind == "incomplete" ? "incomplete" : "fail";
                    record["status"] = outcome;
                    record["findings"].push_back(finding_json(loaded, snapshot, snapshot_hash, assertion, *finding));
                    if (single_failures) {
                        if (!snapshot.event) {
                            scope = "baseline";
                            baseline_failed_requirements.push_back(assertion.id);
                        } else if (snapshot.event->type == model::EventType::router_down &&
                                   snapshot.event->target_index == assertion.source) {
                            scope = "source_outage";
                        } else if (finding->kind == "destination_down" && snapshot.event->type == model::EventType::router_down && snapshot.event->target_index ==
                                   loaded.topology.scenario.prefixes[assertion.destination_prefix].origin) {
                            scope = "destination_outage";
                        } else { scope = baseline_failures.contains(assertion.id) ? "baseline" : "network"; }
                        record["findings"][0]["reproduction_argv"][1] = "n-1";
                    }
                    // Expected endpoint outages do not affect the sweep outcome.
                    if (scope != "source_outage" && scope != "destination_outage" && status != "incomplete") {
                        status = outcome;
                    }
                }
                if (single_failures) { record["failure_scope"] = scope; }
                charge(bytes, record.dump().size() + 128 + record.at("findings").size() * 128,
                       limits.max_output_bytes, "canonical output byte budget exceeded");
                assertions.push_back(std::move(record));
            }
            Json failure_case;
            if (single_failures) {
                if (snapshot.event) {
                    failure_case = resilience_case(loaded.topology, *baseline_tables, snapshot, assertions, id);
                    charge(bytes, failure_case.dump().size() + 128, limits.max_output_bytes,
                           "canonical output byte budget exceeded");
                } else {
                    charge(bytes, baseline_failed_requirements.dump().size(), limits.max_output_bytes,
                           "canonical output byte budget exceeded");
                }
            }
            Json event;
            if (snapshot.event) {
                const auto& value = *snapshot.event;
                event = Json{{"id", value.id}, {"sequence", value.sequence}, {"at_ns", value.at_ns},
                    {"type", model::event_type_name(value.type)}, {"disposition", snapshot.applied ? "applied" : "noop"},
                    {"snapshot_sha256", snapshot_hash}, {"route_entries", snapshot.tables.route_entries},
                    {"next_hop_references", snapshot.tables.next_hop_references}};
            }
            charge(bytes, event.dump().size(), limits.max_output_bytes, "canonical output byte budget exceeded");
            snapshot_document.update(identity);
            if (metrics) {
                sample.destination_analyses = cache.size();
                sample.retained_snapshots = summary.completed_snapshots;
                sample.steady_rss_bytes = bench::steady_rss_bytes();
            }
            // Publish a snapshot and all of its assertions together. A failed
            // candidate contributes neither an event nor partial assertions.
            if (summary.completed_snapshots != 0) { published_snapshots += ','; }
            detail::append_with_array(published_snapshots, snapshot_document, "routes", snapshot_routes);
            published_bytes = published_snapshots.size();
            ++summary.completed_snapshots;
            if (single_failures) {
                if (snapshot.event) {
                    summary.network_requirement_failures += failure_case.at("failed_requirements").size();
                    summary.endpoint_outages += failure_case.at("endpoint_outages").size();
                    summary.redundancy_reductions += failure_case.at("redundancy_reductions").size();
                    result["resilience"]["cases"].push_back(std::move(failure_case));
                    result["resilience"]["completed_cases"] = result["resilience"]["cases"].size();
                } else {
                    baseline_tables = &snapshot.tables;
                    for (const auto& assertion : baseline_failed_requirements) {
                        baseline_failures.insert(assertion.get<std::string>());
                    }
                    summary.baseline_requirement_failures = baseline_failed_requirements.size();
                    result["resilience"]["baseline_failed_requirements"] = std::move(baseline_failed_requirements);
                }
            }
            if (snapshot.event) {
                result["events"].push_back(std::move(event));
                if (snapshot.applied) { ++summary.applied_events; }
                else { ++summary.noop_events; }
            }
            for (auto& record : assertions) { result["assertions"].push_back(std::move(record)); }
            if (status != "pass" && result["status"] != "incomplete") { result["status"] = status; }
            if (metrics) {
                metrics->core_processing_ns += sample.processing_ns;
                metrics->snapshots.push_back(std::move(sample));
            }
        }, limits.routing, metrics ? engine::BeforeSnapshot([&] { start = Clock::now(); }) : engine::BeforeSnapshot{});
    } catch (const std::exception& error) {
        published_snapshots.resize(published_bytes);
        result["status"] = "incomplete";
        result["incomplete_reason"] = error.what();
    }
    if (result["status"] == "incomplete") {
        if (!result.contains("incomplete_reason")) { result["incomplete_reason"] = "incomplete reachability analysis"; }
        result["completed_snapshots"] = summary.completed_snapshots;
        result["requested_snapshots"] = count + 1;
    }
    published_snapshots += ']';
    std::string serialized;
    const auto hash = digest_with_array(result, "snapshots", published_snapshots, serialized);
    result["canonical_sha256"] = hash;
    for (auto& assertion : result["assertions"]) {
        for (auto& finding : assertion["findings"]) { finding["result_sha256"] = hash; }
    }
    summary.status = result.at("status").get<std::string>();
    summary.canonical_sha256 = hash;
    const auto code = detail::status_code(summary.status);
    serialized.clear();
    const auto offset = detail::append_with_array(serialized, result, "snapshots", {});
    published_snapshots.insert(0, serialized, 0, offset);
    published_snapshots.append(serialized, offset);
    return {std::move(published_snapshots), code, std::move(summary)};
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
Json detail::read_result(const std::filesystem::path& file) {
    std::ifstream stream(file, std::ios::binary);
    if (!stream) { throw input::InputError("cannot read result file"); }
    std::string content;
    char buffer[8192];
    while (stream.read(buffer, sizeof(buffer)) || stream.gcount() != 0) {
        if (content.size() + static_cast<std::size_t>(stream.gcount()) > 64U * 1024U * 1024U) {
            throw input::InputError("result input byte budget exceeded");
        }
        content.append(buffer, static_cast<std::size_t>(stream.gcount()));
    }
    if (stream.bad()) { throw input::InputError("result read failed"); }
    if (content.find('\0') != std::string::npos) { throw input::InputError("invalid result JSON: raw NUL byte"); }
    try {
        std::vector<std::set<std::string>> keys;
        auto result = Json::parse(content, [&](int depth, Json::parse_event_t event, Json& parsed) {
            if (depth > 128) { throw input::InputError("result nesting budget exceeded"); }
            if (event == Json::parse_event_t::object_start) { keys.emplace_back(); }
            if (event == Json::parse_event_t::key && !keys.back().insert(parsed.get<std::string>()).second) {
                throw input::InputError("duplicate result JSON key");
            }
            if (event == Json::parse_event_t::object_end) { keys.pop_back(); }
            return true;
        });
        if (result.at("schema_version") != 1 || result.at("model") != model_id) {
            throw input::InputError("unsupported result schema/model");
        }
        const bool single_failures = result.contains("analysis_mode");
        if ((single_failures && result.at("analysis_mode") != "n-1") ||
            single_failures != result.contains("resilience")) {
            throw input::InputError("unsupported result analysis mode");
        }
        const auto hash = result.at("canonical_sha256").get<std::string>();
        if (!result.at("assertions").is_array()) { throw input::InputError("result assertions must be an array"); }
        // Strip and restore the digest fields in place to avoid copying a
        // potentially large retained history just to verify its projection.
        result.erase("canonical_sha256");
        for (auto& record : result.at("assertions")) {
            for (auto& finding : record.at("findings")) {
                if (finding.at("result_sha256") != hash) { throw input::InputError("finding result digest mismatch"); }
                finding.erase("result_sha256");
            }
        }
        if (digest(result) != hash) { throw input::InputError("canonical result digest mismatch"); }
        result["canonical_sha256"] = hash;
        for (auto& record : result.at("assertions")) {
            for (auto& finding : record.at("findings")) { finding["result_sha256"] = hash; }
        }
        std::string surrounding_fields;
        for (const auto& snapshot : array(result, "snapshots")) {
            const auto snapshot_hash = field(snapshot, "sha256");
            Json physical{{"available_routers", snapshot.at("available_routers")},
                {"administratively_up_links", snapshot.at("administratively_up_links")}, {"routes", nullptr}};
            if (digest_with_array(physical, "routes", snapshot.at("routes").dump(), surrounding_fields) != snapshot_hash) {
                throw input::InputError("snapshot digest mismatch");
            }
        }
        validate_result(result);
        return result;
    } catch (const Json::exception& error) {
        throw input::InputError(std::string("invalid result JSON: ") + error.what());
    }
}
SimulationOutput explain(const std::filesystem::path& file, const std::string& assertion) {
    const auto result = detail::read_result(file);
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
