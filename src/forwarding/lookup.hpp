#pragma once

#include "routeproof/forwarding/table.hpp"

namespace routeproof::forwarding {
// Only routes to the requested origin are guaranteed to be present.
[[nodiscard]] Tables baseline_for_origin(const model::Topology& topology, model::RouterIndex origin);
}
