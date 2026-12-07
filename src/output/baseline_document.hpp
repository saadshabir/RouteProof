#pragma once

#include "routeproof/output/baseline.hpp"
#include <nlohmann/json_fwd.hpp>

namespace routeproof::output::detail {
// The physical fields are also the projection that replay hashes.
[[nodiscard]] nlohmann::json physical_snapshot(const model::Topology& topology,
    const spf::PhysicalState& state, const forwarding::Tables& tables);
[[nodiscard]] nlohmann::json hop_json(const model::Topology& topology, const spf::NextHop& hop);
}
