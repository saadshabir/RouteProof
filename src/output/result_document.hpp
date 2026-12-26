#pragma once

#include <filesystem>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace routeproof::output::detail {
// Keys and route pointers borrow the immutable result document.
using RouteKey = std::pair<std::string_view, std::string_view>;
using Routes = std::vector<std::pair<RouteKey, const nlohmann::json*>>;

struct Snapshot {
    const nlohmann::json* document;
    std::vector<std::pair<std::string_view, const nlohmann::json*>> assertions;
    Routes routes;
    // Borrowed from the physical delta during validation. Empty for baseline and no-ops.
    std::string_view changed_component{};

    const nlohmann::json* find_route(RouteKey) const;
};

// Snapshot views borrow the owned JSON. Moving it transfers the underlying
// containers intact, but a copy would leave pointers into another document.
struct ResultDocument {
    explicit ResultDocument(nlohmann::json result);
    ResultDocument(ResultDocument&&) = default;
    ResultDocument(const ResultDocument&) = delete;

    nlohmann::json document;
    std::vector<Snapshot> snapshots;

    const Snapshot& select(std::string_view id) const;
    bool incomplete() const;
    nlohmann::json identity() const;
    nlohmann::json selection(const Snapshot&) const;
};

std::string digest(const nlohmann::json&);
std::string digest_with_array(const nlohmann::json&, std::string_view field, std::string_view array,
                              std::string& surrounding_fields);
[[nodiscard]] ResultDocument read_result(const std::filesystem::path&);
void validate_result(ResultDocument&);
int status_code(std::string_view status);

using Hop = std::tuple<std::string_view, std::string_view, std::string_view>;
using Hops = std::set<Hop>;
Hops index_hops(const nlohmann::json& rows);
std::string_view field(const nlohmann::json&, const char* key);
const nlohmann::json& array(const nlohmann::json&, const char* key);
}
