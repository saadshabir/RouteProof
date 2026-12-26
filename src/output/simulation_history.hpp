#pragma once

#include "baseline_document.hpp"
#include "routeproof/engine/replay.hpp"
#include "routeproof/output/simulation.hpp"
#include <nlohmann/json.hpp>
#include <optional>
#include <vector>

namespace routeproof::output::detail {
// Ordered by severity so a later failure cannot mask an incomplete check.
enum class Outcome { pass, fail, incomplete };
enum class Scope { none, baseline, network, source_outage, destination_outage };
const char* name(Outcome);
const char* name(Scope);

struct AssertionResult {
    Outcome outcome;
    Scope scope;
    std::optional<analysis::Finding> finding;
};

// Both arrays retain canonical bytes. Until commit(), an interrupted candidate
// can be discarded by truncating them to the last published boundaries.
class SimulationHistory {
public:
    SimulationHistory(const input::LoadedScenario& loaded, bool sweep)
        : loaded_(loaded), sweep_(sweep), writer_(loaded.topology) {}

    // Return the encoded sizes before the conservative publication allowances.
    std::size_t begin(const engine::Snapshot&, const std::string& id);
    std::size_t append(const engine::Snapshot&, const model::ReachabilityAssertion&,
                       const AssertionResult&);
    const std::string& snapshot_hash() const { return hash_; }
    void commit();
    SimulationOutput finish(nlohmann::json& result, SimulationSummary summary);

private:
    const input::LoadedScenario& loaded_;
    bool sweep_;
    SnapshotWriter writer_;
    nlohmann::json snapshot_;
    std::string routes_, hash_, fields_, id_;
    std::size_t route_offset_ = 0;
    std::string snapshots_ = "[", assertions_ = "[";
    std::vector<std::size_t> finding_offsets_;
    std::size_t snapshot_end_ = 1, assertion_end_ = 1, finding_count_ = 0;
};
}
