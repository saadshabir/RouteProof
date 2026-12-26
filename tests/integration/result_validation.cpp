#include "output/result_document.hpp"
#include "routeproof/output/simulation.hpp"
#include <nlohmann/json.hpp>

#include <iostream>
#include <stdexcept>
#include <utility>

namespace {
using namespace routeproof;
using Json = nlohmann::json;
void validate_result(const Json& result) {
    output::detail::ResultDocument run(result);
    output::detail::validate_result(run);
}

void reject(const Json& result, const char* message) {
    try { validate_result(result); } catch (const input::InputError&) { return; }
    throw std::runtime_error(message);
}

void check_library_order(input::LoadedScenario loaded) {
    // Reindex the diamond without changing its endpoints. Its authored events
    // only target bd, cd and d, and the assertion still runs from a to d.
    auto scenario = loaded.topology.scenario;
    std::swap(scenario.routers[1], scenario.routers[2]);
    const auto remap = [](auto r) { return r == 1 || r == 2 ? 3 - r : r; };
    for (auto& link : scenario.links) {
        link.a = remap(link.a);
        link.b = remap(link.b);
    }
    std::swap(scenario.links[0], scenario.links[1]);
    loaded.topology = model::build_topology(std::move(scenario));
    const auto replay = Json::parse(output::simulate(loaded).json);
    const auto sweep = Json::parse(output::n_minus_one(loaded).json);
    if (replay.at("assertions")[2].at("findings")[0].at("reachable_component") != Json::array({"a", "c", "b"}) ||
        sweep.at("resilience").at("cases")[0].at("failure").at("target") != "ac") {
        throw std::runtime_error("fixture did not exercise topology order");
    }
    validate_result(replay);
    validate_result(sweep);
}

// Exercise the semantic validator directly so the stress cases measure lookup
// work independently of JSON parsing and digest verification. The CTest timeout
// guards against repeated full scans without a host-specific timing assertion.
void repeat_assertion(Json& result, int count) {
    auto& records = result.at("assertions");
    for (int i = 1; i < count; ++i) {
        auto record = records.front();
        record["assertion_id"] = record["findings"][0]["assertion_id"] = "check-" + std::to_string(i);
        records.push_back(std::move(record));
    }
}

void check_component(Json result) {
    auto& available = result.at("snapshots")[0].at("available_routers");
    auto& component = result.at("assertions")[0].at("findings")[0].at("reachable_component");
    for (int i = 0; i < 16000; ++i) {
        const auto id = "r" + std::to_string(100000 + i);
        available.push_back(id);
        component.push_back(id);
    }
    repeat_assertion(result, 16);
    validate_result(result);
    result.at("assertions").back().at("findings")[0].at("reachable_component").back() = "missing";
    reject(result, "accepted an unavailable component member");
}

void check_parallel_hops(Json result, Json route) {
    // A stale route still references parallel links that are all down.
    auto& hops = route.at("next_hops");
    hops.clear();
    for (int i = 0; i < 20000; ++i) {
        const auto link = "ab" + std::to_string(100000 + i);
        hops.push_back({{"neighbor", "b"}, {"link", link}, {"interface", link + "@a"}});
    }
    auto& finding = result.at("assertions")[0].at("findings")[0];
    finding.erase("reachable_component");
    finding.erase("unreachable_origin");
    finding.erase("frontier");
    finding["kind"] = finding["terminal_reason"] = "link_down";
    finding["message"] = "Universal ECMP delivery failed: link_down";
    auto& step = finding["path"][0];
    step["route_decision"] = {{"kind", route.at("kind")}, {"metric", route.at("metric")}};
    step["next_hop"] = hops.back();
    result.at("snapshots")[0].at("routes").push_back(std::move(route));
    repeat_assertion(result, 5000);
    validate_result(result);
    auto& last = result.at("assertions").back().at("findings")[0].at("path")[0].at("next_hop");
    last["neighbor"] = "c";
    reject(result, "accepted an absent hop after repeated successful lookups");
}
}  // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) { throw std::runtime_error("expected diamond fixture"); }
        const auto loaded = routeproof::input::load_scenario(argv[1]);
        check_library_order(loaded);
        auto scenario = Json::parse(loaded.normalized_json);
        scenario["events"].clear();
        for (auto& link : scenario["links"]) {
            if (link["b"] == "d") { link["initial_state"] = "down"; }
        }
        const auto partition = routeproof::input::parse_scenario(scenario.dump());
        const auto result = Json::parse(routeproof::output::simulate(partition).json);
        check_component(result);
        const auto replay = Json::parse(routeproof::output::simulate(loaded).json);
        check_parallel_hops(result, replay.at("snapshots")[0].at("routes")[0]);
        std::cout << "PASS library snapshot order, large components and repeated ECMP witnesses\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
