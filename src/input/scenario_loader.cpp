#include "routeproof/input/scenario_loader.hpp"
#include "document.hpp"
#include "sha256.hpp"
#include "utf8.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace routeproof::input {
namespace {

using Json = nlohmann::json;
using Node = detail::Node;
using detail::scalar_string;
using detail::is_unsigned_decimal_text;
using namespace routeproof::model;

constexpr std::uint64_t kOspfInfinity = 0x00ffffffU;
constexpr std::uint64_t kMaximumInputInteger =
    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

std::string location_message(const std::string& source, const std::size_t line,
                             const std::size_t column,
                             const std::string& message) {
    std::ostringstream output;
    output << source;
    if (line != 0U) {
        output << ':' << line;
        if (column != 0U) {
            output << ':' << column;
        }
    }
    output << ": " << message;
    return output.str();
}

[[noreturn]] void fail(const std::string& source, const Node& node,
                       const std::string& message) {
    detail::fail_at(source, node.Mark(), message);
}

void require_map(const Node& node, const std::string& source,
                 const std::string& field) {
    if (!node.IsMap()) {
        fail(source, node, field + " must be a mapping");
    }
}

void require_sequence(const Node& node, const std::string& source,
                      const std::string& field) {
    if (!node.IsSequence()) {
        fail(source, node, field + " must be a sequence");
    }
}

void check_fields(const Node& node, const std::string& source,
                  const std::string& path,
                  const std::initializer_list<std::string_view> required,
                  const std::initializer_list<std::string_view> optional = {}) {
    require_map(node, source, path);
    for (const auto& entry : node.members()) {
        const auto& key = entry.first.Scalar();
        if (std::ranges::find(required, key) == required.end() &&
            std::ranges::find(optional, key) == optional.end()) {
            fail(source, entry.first, path + " contains unsupported field '" + key + "'");
        }
    }
    for (const std::string_view field : required) {
        if (!node[field].IsDefined()) {
            fail(source, node, path + " is missing required field '" +
                                   std::string(field) + "'");
        }
    }
}

std::uint64_t unsigned_integer(const Node& node, const std::string& source,
                              const std::string& field_name,
                              const std::uint64_t minimum,
                              const std::uint64_t maximum) {
    if (!node.IsScalar()) {
        fail(source, node, field_name + " must be an integer scalar");
    }
    const auto& tag = node.Tag();
    constexpr std::string_view integer_tag = "tag:yaml.org,2002:int";
    if (tag == "!" ||
        (tag.rfind("tag:yaml.org,2002:", 0U) == 0U && tag != integer_tag)) {
        fail(source, node, field_name + " must be an integer");
    }
    const auto& value = node.Scalar();
    if (!is_unsigned_decimal_text(value)) {
        fail(source, node, field_name + " must be a nonnegative base-10 integer");
    }
    if (value.size() > 1U && value.front() == '0') {
        fail(source, node, field_name + " must use canonical decimal notation");
    }
    std::uint64_t result = 0U;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size()) {
        fail(source, node, field_name + " is outside the supported integer range");
    }
    if (result < minimum || result > maximum) {
        fail(source, node, field_name + " must be in " + std::to_string(minimum) +
                               ".." + std::to_string(maximum));
    }
    return result;
}

void validate_id(const std::string& value, const Node& node, const std::string& source,
                 const std::string& field_name) {
    const auto alphanumeric = [](const char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    const auto valid = [&](const char c) {
        return alphanumeric(c) || c == '_' || c == '.' || c == '-';
    };
    if (value.empty() || value.size() > 64U || !alphanumeric(value.front()) ||
        !std::ranges::all_of(value, valid)) {
        fail(source, node, field_name + " must match [A-Za-z0-9][A-Za-z0-9_.-]* "
                               "and contain at most 64 characters");
    }
}

std::string read_id(const Node& node, const std::string& source, const std::string& field_name) {
    std::string id = scalar_string(node, source, field_name);
    validate_id(id, node, source, field_name);
    return id;
}

using IndexById = std::map<std::string, std::size_t, std::less<>>;

std::size_t resolve_target(const IndexById& ids, const char* kind, const std::string& id,
                           const Node& node, const std::string& source, const std::string& field) {
    const auto target = ids.find(id);
    if (target == ids.end()) {
        fail(source, node, field + " references unknown " + kind + " '" + id + "'");
    }
    return target->second;
}

std::size_t read_target(const IndexById& ids, const char* kind, const Node& node,
                        const std::string& source, const std::string& field) {
    return resolve_target(ids, kind, read_id(node, source, field), node, source, field);
}

IPv4Address parse_ipv4(const std::string& text, const Node& node,
                       const std::string& source, const std::string& field_name) {
    std::uint32_t address = 0U;
    std::size_t start = 0U;
    for (std::size_t octet_index = 0U; octet_index < 4U; ++octet_index) {
        const std::size_t end = octet_index == 3U ? text.size() : text.find('.', start);
        if (end == std::string::npos || end == start) {
            fail(source, node, field_name + " must be a canonical dotted-decimal IPv4 address");
        }
        const std::string_view octet{text.data() + start, end - start};
        if (!is_unsigned_decimal_text(octet) || (octet.size() > 1U && octet.front() == '0')) {
            fail(source, node, field_name + " must use canonical dotted-decimal IPv4 notation");
        }
        unsigned int value = 0U;
        const auto [parsed_end, error] =
            std::from_chars(octet.data(), octet.data() + octet.size(), value);
        if (error != std::errc{} || parsed_end != octet.data() + octet.size() || value > 255U) {
            fail(source, node, field_name + " contains an IPv4 octet outside 0..255");
        }
        address = static_cast<std::uint32_t>((address << 8U) | value);
        start = end + 1U;
    }
    return IPv4Address{address};
}

IPv4Prefix parse_prefix(const std::string& text, const Node& node,
                        const std::string& source, const std::string& field_name) {
    const std::size_t slash = text.find('/');
    if (slash == std::string::npos || text.find('/', slash + 1U) != std::string::npos) {
        fail(source, node, field_name + " must be an IPv4 network in address/prefix-length form");
    }
    const std::string address_text = text.substr(0U, slash);
    const std::string length_text = text.substr(slash + 1U);
    const IPv4Address address = parse_ipv4(address_text, node, source, field_name);
    if (!is_unsigned_decimal_text(length_text) || (length_text.size() > 1U && length_text.front() == '0')) {
        fail(source, node, field_name + " prefix length must be canonical decimal 1..32");
    }
    unsigned int length = 0U;
    const auto [end, error] = std::from_chars(length_text.data(),
                                               length_text.data() + length_text.size(), length);
    if (error != std::errc{} || end != length_text.data() + length_text.size() || length > 32U) {
        fail(source, node, field_name + " prefix length must be in 1..32");
    }
    if (length == 0U) {
        fail(source, node, field_name + " default route '" + text +
                               "' is unsupported in ospf_spf_v1");
    }
    const std::uint32_t mask = 0xffffffffU << (32U - length);
    if ((address.value & mask) != address.value) {
        fail(source, node, field_name + " must name the canonical network address");
    }
    return IPv4Prefix{address, static_cast<std::uint8_t>(length)};
}

bool read_initial_state(const Node& node, const std::string& source,
                        const std::string& field_name) {
    if (!node.IsDefined()) {
        return true;
    }
    const std::string state = scalar_string(node, source, field_name);
    if (state == "up") {
        return true;
    }
    if (state == "down") {
        return false;
    }
    fail(source, node, field_name + " must be 'up' or 'down'");
}

Json normalized_representation(const Scenario& scenario) {
    Json routers = Json::array();
    routers.get_ref<Json::array_t&>().reserve(scenario.routers.size());
    for (const Router& router : scenario.routers) {
        routers.push_back(Json{{"id", router.id},
                               {"initial_state", router.initially_available ? "up" : "down"},
                               {"router_id", IPv4Address{router.router_id}.to_string()}});
    }

    Json links = Json::array();
    for (const Link& link : scenario.links) {
        links.push_back(Json{{"a", scenario.routers[link.a].id},
                             {"b", scenario.routers[link.b].id},
                             {"cost_ab", link.cost_ab},
                             {"cost_ba", link.cost_ba},
                             {"id", link.id},
                             {"initial_state", link.initially_admin_up ? "up" : "down"}});
    }

    Json prefixes = Json::array();
    prefixes.get_ref<Json::array_t&>().reserve(scenario.prefixes.size());
    for (const Prefix& prefix : scenario.prefixes) {
        prefixes.push_back(Json{{"origin", scenario.routers[prefix.origin].id},
                                {"prefix", prefix.network.to_string()},
                                {"stub_cost", prefix.stub_cost}});
    }

    Json events = Json::array();
    for (const Event& event : scenario.events) {
        Json item{{"at_ns", event.at_ns},
                  {"id", event.id},
                  {"seq", event.sequence},
                  {"type", event_type_name(event.type)}};
        if (event.type == EventType::link_down || event.type == EventType::link_up) {
            item["link"] = scenario.links[event.target_index].id;
        } else {
            item["router"] = scenario.routers[event.target_index].id;
        }
        events.push_back(std::move(item));
    }

    Json assertions = Json::array();
    for (const ReachabilityAssertion& assertion : scenario.assertions) {
        assertions.push_back(Json{{"destination", assertion.destination.to_string()},
                                  {"id", assertion.id},
                                  {"quantifier", "all"},
                                  {"scope", "every_snapshot"},
                                  {"source", scenario.routers[assertion.source].id},
                                  {"type", "must_reach"}});
    }

    return Json{{"assertions", std::move(assertions)},
                {"events", std::move(events)},
                {"links", std::move(links)},
                {"model", "ospf_spf_v1"},
                {"name", scenario.name},
                {"prefixes", std::move(prefixes)},
                {"routers", std::move(routers)},
                {"schema_version", 1}};
}

Scenario parse_document(const Node& root, const std::string& source) {
    check_fields(root, source, "scenario",
                 {"schema_version", "name", "model", "routers", "links", "prefixes",
                  "events", "assertions"});

    unsigned_integer(root["schema_version"], source, "schema_version", 1U, 1U);
    const Node model_node = root["model"];
    if (scalar_string(model_node, source, "model") != "ospf_spf_v1") {
        fail(source, model_node, "only model 'ospf_spf_v1' is supported");
    }

    Scenario scenario;
    const Node name_node = root["name"];
    scenario.name = scalar_string(name_node, source, "name");
    std::size_t name_characters = 0;
    std::string_view name = scenario.name;
    while (!name.empty()) {
        const auto width = routeproof::detail::utf8_width(name);
        if (width == 0) {
            fail(source, name_node, "name must contain valid UTF-8 text");
        }
        name.remove_prefix(width);
        ++name_characters;
    }
    if (name_characters == 0U || name_characters > 128U) {
        fail(source, name_node, "name must contain 1..128 characters");
    }

    IndexById router_by_id;
    std::set<std::uint32_t> router_ids;
    const Node routers_node = root["routers"];
    require_sequence(routers_node, source, "routers");
    if (routers_node.sequence_size() == 0U) {
        fail(source, routers_node, "routers must contain at least one router");
    }
    scenario.routers.reserve(routers_node.sequence_size());
    for (std::size_t index = 0U; index < routers_node.sequence_size(); ++index) {
        const Node item = routers_node[index];
        const std::string path = "routers[" + std::to_string(index) + "]";
        check_fields(item, source, path, {"id", "router_id"}, {"initial_state"});
        const Node id_node = item["id"];
        const std::string id = read_id(id_node, source, path + ".id");
        const Node router_id_node = item["router_id"];
        const std::string router_id_text =
            scalar_string(router_id_node, source, path + ".router_id");
        const std::uint32_t router_id =
            parse_ipv4(router_id_text, router_id_node, source, path + ".router_id").value;
        router_by_id.emplace_hint(router_by_id.end(), id, index);
        if (router_by_id.size() != index + 1) {
            fail(source, id_node, "duplicate router id '" + id + "'");
        }
        router_ids.emplace_hint(router_ids.end(), router_id);
        if (router_ids.size() != index + 1) {
            fail(source, router_id_node, "duplicate numeric OSPF router_id '" +
                                           router_id_text + "'");
        }
        scenario.routers.push_back(
            Router{id, router_id,
                   read_initial_state(item["initial_state"], source,
                                      path + ".initial_state")});
    }
    if (!std::ranges::is_sorted(scenario.routers, {}, &Router::id)) {
        std::ranges::sort(scenario.routers, {}, &Router::id);
    }
    RouterIndex router_index = 0;
    for (auto& entry : router_by_id) { entry.second = router_index++; }

    IndexById link_by_id;
    const Node links_node = root["links"];
    require_sequence(links_node, source, "links");
    scenario.links.reserve(links_node.sequence_size());
    for (std::size_t index = 0U; index < links_node.sequence_size(); ++index) {
        const Node item = links_node[index];
        const std::string path = "links[" + std::to_string(index) + "]";
        check_fields(item, source, path, {"id", "a", "b", "cost_ab", "cost_ba"}, {"initial_state"});
        const Node id_node = item["id"];
        Link link;
        link.id = read_id(id_node, source, path + ".id");
        if (!link_by_id.emplace(link.id, scenario.links.size()).second) {
            fail(source, id_node, "duplicate link id '" + link.id + "'");
        }
        const Node a_node = item["a"];
        const Node b_node = item["b"];
        const std::string a = scalar_string(a_node, source, path + ".a");
        const std::string b = scalar_string(b_node, source, path + ".b");
        validate_id(a, a_node, source, path + ".a");
        validate_id(b, b_node, source, path + ".b");
        link.a = resolve_target(router_by_id, "router", a, a_node, source, path + ".a");
        link.b = resolve_target(router_by_id, "router", b, b_node, source, path + ".b");
        if (link.a == link.b) {
            fail(source, item, path + " cannot connect a router to itself");
        }
        link.cost_ab = static_cast<std::uint16_t>(unsigned_integer(
            item["cost_ab"], source, path + ".cost_ab", 1U, 65535U));
        link.cost_ba = static_cast<std::uint16_t>(unsigned_integer(
            item["cost_ba"], source, path + ".cost_ba", 1U, 65535U));
        link.initially_admin_up = read_initial_state(item["initial_state"], source, path + ".initial_state");
        // Router indices already follow the canonical router ID order.
        if (link.b < link.a) {
            std::swap(link.a, link.b);
            std::swap(link.cost_ab, link.cost_ba);
        }
        link.interface_a = link.id + "@" + scenario.routers[link.a].id;
        link.interface_b = link.id + "@" + scenario.routers[link.b].id;
        scenario.links.push_back(std::move(link));
    }
    std::ranges::sort(scenario.links, {}, &Link::id);
    LinkIndex link_index = 0;
    for (auto& entry : link_by_id) { entry.second = link_index++; }

    const Node prefixes_node = root["prefixes"];
    require_sequence(prefixes_node, source, "prefixes");
    if (prefixes_node.sequence_size() == 0U) {
        fail(source, prefixes_node, "prefixes must contain at least one prefix");
    }
    scenario.prefixes.reserve(prefixes_node.sequence_size());
    for (std::size_t index = 0U; index < prefixes_node.sequence_size(); ++index) {
        const Node item = prefixes_node[index];
        const std::string path = "prefixes[" + std::to_string(index) + "]";
        check_fields(item, source, path, {"prefix", "origin", "stub_cost"});
        const Node prefix_node = item["prefix"];
        const IPv4Prefix network = parse_prefix(
            scalar_string(prefix_node, source, path + ".prefix"), prefix_node, source,
            path + ".prefix");
        const RouterIndex origin = read_target(router_by_id, "router", item["origin"], source,
                                               path + ".origin");
        const auto stub_cost = static_cast<std::uint16_t>(unsigned_integer(
            item["stub_cost"], source, path + ".stub_cost", 1U, 65535U));
        scenario.prefixes.push_back(Prefix{network, origin, stub_cost});
    }
    std::sort(scenario.prefixes.begin(), scenario.prefixes.end(),
              [](const Prefix& left, const Prefix& right) {
                  return std::tie(left.network.network.value, left.network.length, left.origin,
                                  left.stub_cost) <
                         std::tie(right.network.network.value, right.network.length, right.origin,
                                  right.stub_cost);
              });
    std::uint64_t previous_end = 0U;
    for (const Prefix& prefix : scenario.prefixes) {
        if (prefix.network.network.value < previous_end) {
            fail(source, prefixes_node,
                 "prefixes must be disjoint; overlapping prefix '" +
                     prefix.network.to_string() + "'");
        }
        previous_end = prefix.network.end_exclusive();
    }

    constexpr std::array event_types{EventType::link_down, EventType::link_up,
                                     EventType::router_down, EventType::router_up};
    std::map<std::uint64_t, YAML::Mark> event_marks;
    std::set<std::string> event_ids;
    const Node events_node = root["events"];
    require_sequence(events_node, source, "events");
    for (std::size_t index = 0U; index < events_node.sequence_size(); ++index) {
        const Node item = events_node[index];
        const std::string path = "events[" + std::to_string(index) + "]";
        check_fields(item, source, path, {"id", "seq", "at_ns", "type"}, {"link", "router"});
        const Node id_node = item["id"];
        Event event;
        event.id = read_id(id_node, source, path + ".id");
        if (!event_ids.insert(event.id).second) {
            fail(source, id_node, "duplicate event id '" + event.id + "'");
        }
        const Node sequence_node = item["seq"];
        event.sequence = unsigned_integer(sequence_node, source, path + ".seq", 1U,
                                          kMaximumInputInteger);
        if (!event_marks.emplace(event.sequence, item.Mark()).second) {
            fail(source, sequence_node, "event sequence numbers must be unique");
        }
        event.at_ns = unsigned_integer(item["at_ns"], source, path + ".at_ns", 0U,
                                       kMaximumInputInteger);
        const Node type_node = item["type"];
        const std::string type = scalar_string(type_node, source, path + ".type");
        const auto parsed_type = std::ranges::find_if(event_types, [&](EventType candidate) {
            return type == event_type_name(candidate);
        });
        if (parsed_type == event_types.end()) {
            fail(source, type_node, path + ".type must be link_down, link_up, router_down, or router_up");
        }
        event.type = *parsed_type;
        const bool link = event.type == EventType::link_down || event.type == EventType::link_up;
        const char* kind = link ? "link" : "router";
        const Node target = item[kind];
        if (!target.IsDefined() || item[link ? "router" : "link"].IsDefined()) {
            fail(source, item, path + " requires exactly one '" + kind + "' target for " + type);
        }
        event.target_index = read_target(link ? link_by_id : router_by_id, kind, target,
                                         source, path + "." + kind);
        scenario.events.push_back(std::move(event));
    }
    std::ranges::sort(scenario.events, {}, &Event::sequence);
    std::uint64_t previous_at_ns = 0U;
    for (const Event& event : scenario.events) {
        if (event.at_ns < previous_at_ns) {
            detail::fail_at(source, event_marks.at(event.sequence),
                            "event at_ns values must be nondecreasing in sequence order");
        }
        previous_at_ns = event.at_ns;
    }

    const Node assertions_node = root["assertions"];
    require_sequence(assertions_node, source, "assertions");
    std::set<std::string> assertion_ids;
    for (std::size_t index = 0U; index < assertions_node.sequence_size(); ++index) {
        const Node item = assertions_node[index];
        const std::string path = "assertions[" + std::to_string(index) + "]";
        check_fields(item, source, path,
                     {"id", "type", "source", "destination", "quantifier", "scope"});
        const Node id_node = item["id"];
        const std::string id = read_id(id_node, source, path + ".id");
        if (!assertion_ids.insert(id).second) {
            fail(source, id_node, "duplicate assertion id '" + id + "'");
        }
        const Node type_node = item["type"];
        if (scalar_string(type_node, source, path + ".type") != "must_reach") {
            fail(source, type_node, "only assertion type 'must_reach' is supported");
        }
        const RouterIndex source_router = read_target(router_by_id, "router", item["source"], source,
                                                      path + ".source");
        const Node destination_node = item["destination"];
        const IPv4Address destination = parse_ipv4(
            scalar_string(destination_node, source, path + ".destination"), destination_node,
            source, path + ".destination");
        const auto next_prefix = std::upper_bound(
            scenario.prefixes.begin(), scenario.prefixes.end(), destination.value,
            [](const std::uint32_t address, const Prefix& prefix) {
                return address < prefix.network.network.value;
            });
        if (next_prefix == scenario.prefixes.begin() ||
            !std::prev(next_prefix)->network.contains(destination)) {
            fail(source, destination_node,
                 path + ".destination must belong to exactly one declared prefix");
        }
        const PrefixIndex destination_prefix = static_cast<PrefixIndex>(
            std::distance(scenario.prefixes.begin(), std::prev(next_prefix)));
        const Node quantifier_node = item["quantifier"];
        if (scalar_string(quantifier_node, source, path + ".quantifier") != "all") {
            fail(source, quantifier_node, "only quantifier 'all' is supported");
        }
        const Node scope_node = item["scope"];
        if (scalar_string(scope_node, source, path + ".scope") != "every_snapshot") {
            fail(source, scope_node, "only scope 'every_snapshot' is supported");
        }
        scenario.assertions.push_back(ReachabilityAssertion{
            id, source_router, destination, destination_prefix});
    }
    std::ranges::sort(scenario.assertions, {}, &ReachabilityAssertion::id);

    std::uint64_t maximum_directional_cost = 0U;
    for (const Link& link : scenario.links) {
        maximum_directional_cost =
            std::max({maximum_directional_cost, static_cast<std::uint64_t>(link.cost_ab),
                      static_cast<std::uint64_t>(link.cost_ba)});
    }
    std::uint64_t maximum_stub_cost = 0U;
    for (const Prefix& prefix : scenario.prefixes) {
        maximum_stub_cost = std::max(maximum_stub_cost,
                                     static_cast<std::uint64_t>(prefix.stub_cost));
    }
    const std::size_t edge_count_size = scenario.routers.size() - 1U;
    if constexpr (sizeof(std::size_t) > sizeof(std::uint64_t)) {
        if (edge_count_size > std::numeric_limits<std::uint64_t>::max()) {
            fail(source, routers_node, "router count exceeds the supported cost-bound range");
        }
    }
    const std::uint64_t maximum_simple_edges = static_cast<std::uint64_t>(edge_count_size);
    if (maximum_directional_cost != 0U &&
        maximum_simple_edges > (kOspfInfinity - 1U - maximum_stub_cost) /
                                   maximum_directional_cost) {
        fail(source, root,
             "cost bound (R - 1) * maximum_directional_cost + maximum_stub_cost must be "
             "less than 0x00ffffff");
    }
    return scenario;
}

}  // namespace

InputError::InputError(std::string source, const std::size_t line,
                       const std::size_t column, std::string message)
    : std::runtime_error(location_message(source, line, column, message)),
      source_(std::move(source)), line_(line), column_(column) {}

InputError::InputError(std::string message)
    : std::runtime_error(location_message("<input>", 0U, 0U, message)),
      source_("<input>") {}

LoadedScenario load_scenario(const std::filesystem::path& path, const InputLimits& limits) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw InputError(path.string(), 0U, 0U, "could not open scenario file");
    }
    const std::size_t maximum_bytes = std::min(
        limits.max_bytes, static_cast<std::size_t>(std::numeric_limits<int>::max()));
    std::string contents;
    std::array<char, 8192U> buffer{};
    while (true) {
        const std::size_t remaining = maximum_bytes - contents.size();
        const std::size_t request = remaining < buffer.size() ? remaining + 1U : buffer.size();
        input.read(buffer.data(), static_cast<std::streamsize>(request));
        const std::size_t count = static_cast<std::size_t>(input.gcount());
        if (count > remaining) {
            throw InputError(path.string(), 0U, 0U,
                             "input exceeds the byte limit of " + std::to_string(maximum_bytes));
        }
        contents.append(buffer.data(), count);
        if (input.bad() || (!input && !input.eof())) {
            throw InputError(path.string(), 0U, 0U, "failed while reading scenario file");
        }
        if (input.eof()) break;
    }
    return parse_scenario(contents, path.string(), limits);
}

LoadedScenario parse_scenario(const std::string_view text, std::string source,
                              const InputLimits& limits) {
    const std::size_t maximum_bytes = std::min(
        limits.max_bytes, static_cast<std::size_t>(std::numeric_limits<int>::max()));
    if (text.size() > maximum_bytes) {
        throw InputError(source, 0U, 0U,
                         "input exceeds the byte limit of " + std::to_string(maximum_bytes));
    }
    Scenario scenario;
    {
        const detail::Document document = detail::read_document(text, source, limits);
        if (!document.root.IsDefined() || document.root.IsNull()) {
            throw InputError(source, 0U, 0U, "scenario document is empty");
        }
        scenario = parse_document(document.root, source);
    }
    const Json normalized = normalized_representation(scenario);
    auto normalized_json = normalized.dump();
    const std::string hash = routeproof::detail::sha256_hex({normalized_json});
    Topology topology = build_topology(std::move(scenario));
    return LoadedScenario{std::move(topology), std::move(normalized_json), hash,
        routeproof::detail::sha256_hex({normalized.at("events").dump()}),
        routeproof::detail::sha256_hex({normalized.at("assertions").dump()}), hash};
}

}  // namespace routeproof::input
