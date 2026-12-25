#pragma once

#include <filesystem>
#include <map>
#include <nlohmann/json_fwd.hpp>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

namespace routeproof::output::detail {
// Shared bounded read and digest/reference verification for result consumers.
[[nodiscard]] nlohmann::json read_result(const std::filesystem::path&);
void validate_result(const nlohmann::json&);
int status_code(std::string_view status);

// Views and route pointers borrow the immutable result document.
using RouteKey = std::pair<std::string_view, std::string_view>;
using Routes = std::map<RouteKey, const nlohmann::json*>;
Routes index_routes(const nlohmann::json& snapshot);
using Hop = std::tuple<std::string_view, std::string_view, std::string_view>;
using Hops = std::set<Hop>;
Hops index_hops(const nlohmann::json& rows);
std::string_view field(const nlohmann::json&, const char* key);
const nlohmann::json& array(const nlohmann::json&, const char* key);
}
