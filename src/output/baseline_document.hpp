#pragma once

#include "routeproof/output/baseline.hpp"
#include <nlohmann/json_fwd.hpp>
#include <array>
#include <string_view>

namespace routeproof::output::detail {
// Keep the large canonical route array as text so replay can hash and publish
// the same bytes without building a JSON tree for every route and next hop.
class SnapshotWriter {
public:
    explicit SnapshotWriter(const model::Topology& topology) : topology_(topology) {}
    [[nodiscard]] nlohmann::json fields(const spf::PhysicalState& state) const;
    void write_routes(std::string& output, const forwarding::Tables& tables);

private:
    void prepare_route_cache();
    const model::Topology& topology_;
    std::vector<model::RouterIndex> router_order_;
    std::vector<std::size_t> prefix_rank_;
    std::vector<std::string> routers_, links_, prefixes_;
    std::vector<std::array<std::string, 2>> interfaces_;
};

// Serialize a canonical JSON object, substituting an already serialized array
// for one existing member. All other fields use the normal JSON encoder.
// Return the position at which the array was inserted.
std::size_t append_with_array(std::string& output, const nlohmann::json& document,
                             std::string_view field, std::string_view array);
[[nodiscard]] nlohmann::json hop_json(const model::Topology& topology, const spf::NextHop& hop);
}
