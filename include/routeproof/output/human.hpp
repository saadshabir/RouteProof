#pragma once

#include "routeproof/model/topology.hpp"
#include <filesystem>
#include <string>
#include <string_view>

namespace routeproof::output {
struct TextReport {
    std::string text;
    int exit_code;
};

enum class ReportView { first_failure, summary };
[[nodiscard]] TextReport describe_result(const std::filesystem::path&, ReportView);
[[nodiscard]] std::string describe_route(const model::Topology&, std::string_view source,
                                         model::IPv4Address destination);
}
