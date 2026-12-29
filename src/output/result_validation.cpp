#include "result_document.hpp"
#include "routeproof/input/scenario_loader.hpp"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace routeproof::output::detail {
using Json = nlohmann::json;
using Text = std::string_view;
using input::InputError;

int status_code(Text status) {
    if (status == "pass") { return 0; }
    if (status == "fail") { return 1; }
    if (status == "incomplete") { return 3; }
    throw InputError("invalid result status");
}

Text field(const Json& value, const char* key) {
    return value.at(key).get_ref<const std::string&>();
}

const Json& array(const Json& value, const char* key) {
    const auto& items = value.at(key);
    if (!items.is_array()) { throw InputError(std::string(key) + " must be an array"); }
    return items;
}

// Canonical rows already arrive in key order. Accept reordering in external
// results, but reject duplicate keys even when separated by other rows.
template<typename Rows>
static void order_unique(Rows& rows, const char* duplicate) {
    const auto key = &Rows::value_type::first;
    if (!std::ranges::is_sorted(rows, {}, key)) { std::ranges::sort(rows, {}, key); }
    if (std::ranges::adjacent_find(rows, {}, key) != rows.end()) { throw InputError(duplicate); }
}

static Routes index_routes(const Json& rows, const char* source) {
    Routes routes;
    routes.reserve(rows.size());
    for (const auto& route : rows) {
        routes.emplace_back(RouteKey{field(route, source), field(route, "prefix")}, &route);
    }
    order_unique(routes, "duplicate router/prefix route");
    return routes;
}

ResultDocument::ResultDocument(Json result) : document(std::move(result)) {
    std::map<Text, std::size_t> indices;
    for (const auto& snapshot : array(document, "snapshots")) {
        if (!indices.emplace(field(snapshot, "id"), snapshots.size()).second) {
            throw InputError("duplicate snapshot ID");
        }
        // Check uniqueness even in snapshots without a witness. All report
        // views use this index without reordering the hashed JSON.
        snapshots.push_back({&snapshot, {}, index_routes(array(snapshot, "routes"), "router")});
    }
    for (const auto& record : array(document, "assertions")) {
        const auto it = indices.find(field(record, "snapshot_id"));
        if (it == indices.end()) { throw InputError("unknown assertion snapshot"); }
        snapshots[it->second].assertions.emplace_back(field(record, "assertion_id"), &record);
    }
    for (auto& snapshot : snapshots) {
        order_unique(snapshot.assertions, "duplicate assertion in snapshot");
    }
}

const Json* Snapshot::find_route(RouteKey key) const {
    const auto row = std::ranges::lower_bound(routes, key, {}, &Routes::value_type::first);
    return row != routes.end() && row->first == key ? row->second : nullptr;
}

static Hop hop_key(const Json& hop) {
    if (hop.size() != 3) { throw InputError("invalid next hop"); }
    return {field(hop, "neighbor"), field(hop, "link"), field(hop, "interface")};
}

Hops index_hops(const Json& rows) {
    Hops hops;
    for (const auto& row : rows) { hops.emplace_hint(hops.end(), hop_key(row)); }
    return hops;
}

namespace {
constexpr auto routers = "available_routers";
constexpr auto links = "administratively_up_links";

std::uint64_t count(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_number_unsigned()) { throw InputError(std::string(key) + " must be a nonnegative integer"); }
    return value.get<std::uint64_t>();
}

void validate_coverage(const Json& result, bool incomplete) {
    const auto size = result.at("snapshots").size();
    const auto events = array(result, "events").size();
    if (events != (size ? size - 1 : 0)) { throw InputError("result event count mismatch"); }
    if (incomplete) {
        const auto requested = count(result, "requested_snapshots");
        if (field(result, "incomplete_reason").empty() || count(result, "completed_snapshots") != size ||
            requested == 0 || requested < size) {
            throw InputError("incomplete result reason/coverage mismatch");
        }
    } else {
        if (!size) { throw InputError("complete result must contain a snapshot"); }
        if (result.contains("incomplete_reason")) { throw InputError("complete result has an incomplete reason"); }
        for (const auto* key : {"completed_snapshots", "requested_snapshots"}) {
            if (result.contains(key) && count(result, key) != size) {
                throw InputError(std::string(key) + " must match the complete snapshot count");
            }
        }
    }

    if (result.contains("resilience")) {
        const auto& sweep = result.at("resilience");
        const auto requested = count(sweep, "requested_cases");
        if (array(sweep, "cases").size() != events || count(sweep, "completed_cases") != events ||
            events > requested || (!incomplete && events != requested) ||
            (incomplete && count(result, "requested_snapshots") - 1 != requested) ||
            sweep.at("redundancy_definition") != "ecmp_first_hops") {
            throw InputError("N-1 coverage mismatch");
        }
    }
}

// Library topologies retain index order, which need not be lexical. Sort
// borrowed views for random-access searches, preserving the saved plan order.
using Ids = std::vector<Text>;

Ids index_ids(const Json& ids) {
    Ids index;
    index.reserve(ids.size());
    for (const auto& id : ids) { index.push_back(id.get_ref<const std::string&>()); }
    if (!std::ranges::is_sorted(index)) { std::ranges::sort(index); }
    if ((!index.empty() && index.front().empty()) || std::ranges::adjacent_find(index) != index.end()) {
        throw InputError("empty or duplicate physical component ID");
    }
    return index;
}

struct SnapshotIndex {
    explicit SnapshotIndex(const Snapshot& view)
        : available(index_ids(array(*view.document, routers))), up_links(index_ids(array(*view.document, links))),
          snapshot(view) {}

    Ids available, up_links;
    const Snapshot& snapshot;

    bool has_hop(const Json& route, const Json& hop) {
        // Build only the sets visited by witnesses, once per route per snapshot.
        auto [it, inserted] = hops.try_emplace(&route);
        if (inserted) { it->second = index_hops(array(route, "next_hops")); }
        return it->second.contains(hop_key(hop));
    }

private:
    std::map<const Json*, Hops> hops;
};

Text removed_id(const Json& larger, const Json& smaller) {
    if (larger.size() != smaller.size() + 1) { throw InputError("expected one physical state change"); }
    const auto [removed, next] = std::mismatch(larger.begin(), larger.end(), smaller.begin(), smaller.end());
    if (!std::equal(removed + 1, larger.end(), next, smaller.end())) {
        throw InputError("unexpected additional physical state change");
    }
    return removed->get_ref<const std::string&>();
}

Text validate_change(const Json& before, const Json& after, const Json& event) {
    const auto type = field(event, "type");
    const bool link = type == "link_down" || type == "link_up";
    if (!link && type != "router_down" && type != "router_up") { throw InputError("invalid event type"); }
    if (event.at("disposition") == "noop") {
        if (before.at("sha256") != after.at("sha256")) { throw InputError("no-op changed snapshot"); }
        return {};
    }
    const auto unchanged = link ? routers : links;
    if (event.at("disposition") != "applied" || before.at(unchanged) != after.at(unchanged)) {
        throw InputError("event disposition/physical state mismatch");
    }
    const auto changed = link ? links : routers;
    const auto& old_ids = array(before, changed);
    const auto& new_ids = array(after, changed);
    return type.ends_with("_down") ? removed_id(old_ids, new_ids) : removed_id(new_ids, old_ids);
}

// A partial sweep retains a prefix of the plan. Administratively up links
// with unavailable endpoints are the only up components omitted from it.
void validate_plan(const Json& baseline, const SnapshotIndex& index, const Json& sweep) {
    for (const auto& [key, route] : index.snapshot.routes) {
        if (!std::ranges::binary_search(index.available, key.first) ||
            !std::ranges::binary_search(index.available, field(*route, "origin"))) {
            throw InputError("unavailable N-1 baseline route endpoint");
        }
    }
    std::set<std::pair<Text, Text>> excluded;
    for (const auto& item : array(sweep, "excluded_components")) {
        const auto kind = field(item, "kind");
        const auto target = field(item, "target");
        const bool up = std::ranges::binary_search(kind == "link" ? index.up_links : index.available, target);
        if ((kind != "link" && kind != "router") || (up && kind == "router") ||
            item.at("reason") != (up ? "endpoint_unavailable" : "already_down") ||
            !excluded.emplace(kind, target).second) {
            throw InputError("invalid N-1 exclusion");
        }
    }
    const auto& cases = sweep.at("cases");
    std::size_t requested = 0;
    auto expect = [&](Text kind, const Json& target) {
        if (requested < cases.size()) {
            const auto& failure = cases[requested].at("failure");
            if (failure.at("kind") != kind || failure.at("target") != target) {
                throw InputError("N-1 failure plan mismatch");
            }
        }
        ++requested;
    };
    for (const auto& id : baseline.at(links)) {
        if (!excluded.contains({"link", id.get_ref<const std::string&>()})) { expect("link", id); }
    }
    for (const auto& id : baseline.at(routers)) { expect("router", id); }
    if (requested != count(sweep, "requested_cases")) { throw InputError("N-1 requested case count mismatch"); }
}

// A single outage cannot add reachability. Consume only matching baseline
// keys and check both impact lists independently (a loss can also reduce ECMP).
void validate_route_impacts(const Routes& baseline, const Routes& current, const Json& entry) {
    const auto& failure = entry.at("failure");
    const auto down = failure.at("kind") == "router" ? field(failure, "target") : Text{};
    const auto losses = index_routes(array(entry, "unreachable_routes"), "source");
    const auto reductions = index_routes(array(entry, "redundancy_reductions"), "source");
    auto loss = losses.begin(), reduction = reductions.begin(), remaining = current.begin();
    for (const auto& [key, route] : baseline) {
        const auto origin = field(*route, "origin");
        if (remaining != current.end() && remaining->first < key) { throw InputError("unexpected N-1 route"); }
        const bool reachable = remaining != current.end() && remaining->first == key;
        if (key.first == down || origin == down) {
            if (reachable) { throw InputError("N-1 route retained at a failed endpoint"); }
            continue;
        }
        if (reachable && field(*remaining->second, "origin") != origin) {
            throw InputError("N-1 route origin mismatch");
        }
        if (!reachable) {
            if (loss == losses.end() || loss->first != key || field(*loss->second, "origin") != origin) {
                throw InputError("N-1 unreachable route mismatch");
            }
            ++loss;
        }
        const auto before = array(*route, "next_hops").size();
        const auto after = reachable ? array(*remaining->second, "next_hops").size() : 0;
        if (reachable) { ++remaining; }
        if (before <= 1 || after >= before) { continue; }
        if (reduction == reductions.end() || reduction->first != key ||
            field(*reduction->second, "origin") != origin ||
            count(*reduction->second, "baseline_next_hops") != before ||
            count(*reduction->second, "remaining_next_hops") != after ||
            reduction->second->at("reachable") != reachable ||
            reduction->second->at("redundancy_lost") != (after < 2)) {
            throw InputError("N-1 ECMP reduction mismatch");
        }
        ++reduction;
    }
    if (remaining != current.end()) { throw InputError("unexpected N-1 route"); }
    if (loss != losses.end() || reduction != reductions.end()) {
        throw InputError("unexpected N-1 route impact");
    }
}

void validate_timeline(ResultDocument& run) {
    const auto& result = run.document;
    const auto& snapshots = result.at("snapshots");
    const bool sweep = result.contains("resilience");
    std::set<Text> event_ids;
    std::uint64_t last_sequence = 0, last_time = 0;
    for (std::size_t i = 0; i < snapshots.size(); ++i) {
        const auto& snapshot = snapshots[i];
        const auto& routes = array(snapshot, "routes");
        if (i == 0) {
            if (snapshot.at("id") != "baseline" || !snapshot.at("event_id").is_null() ||
                !snapshot.at("sequence").is_null()) { throw InputError("invalid baseline identity"); }
            continue;
        }
        const auto& event = result.at("events").at(i - 1);
        const auto sequence = count(event, "sequence");
        const auto time = count(event, "at_ns");
        const auto id = field(event, "id");
        constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
        if (id.empty() || !event_ids.insert(id).second || sequence <= last_sequence || sequence > maximum ||
            time < last_time || time > maximum || snapshot.at("id") != "event-" + std::to_string(sequence) ||
            snapshot.at("event_id") != event.at("id") || count(snapshot, "sequence") != sequence ||
            snapshot.at("sha256") != event.at("snapshot_sha256")) {
            throw InputError("event/snapshot identity or order mismatch");
        }
        last_sequence = sequence;
        last_time = time;
        std::size_t hops = 0;
        for (const auto& route : routes) { hops += array(route, "next_hops").size(); }
        if (count(event, "route_entries") != routes.size() || count(event, "next_hop_references") != hops) {
            throw InputError("event route counts mismatch");
        }
        const auto changed = validate_change(snapshots[sweep ? 0 : i - 1], snapshot, event);
        run.snapshots[i].changed_component = changed;
        if (sweep) {
            const auto& entry = result.at("resilience").at("cases").at(i - 1);
            const auto& failure = entry.at("failure");
            const auto type = failure.at("kind") == "link" ? "link_down" : "router_down";
            if (sequence != i || time != 0 || id != "n-1-" + std::to_string(i) ||
                entry.at("snapshot_id") != snapshot.at("id") || event.at("type") != type ||
                changed.empty() || field(failure, "target") != changed) {
                throw InputError("N-1 failure/snapshot mismatch");
            }
        }
    }
}

void validate_partition(const Json& finding, const SnapshotIndex& index) {
    const auto component = index_ids(array(finding, "reachable_component"));
    for (const auto router : component) {
        if (!std::ranges::binary_search(index.available, router)) { throw InputError("unavailable router in component"); }
    }
    for (const auto& step : finding.at("path")) {
        if (!std::ranges::binary_search(component, field(step, "router"))) {
            throw InputError("path outside reachable component");
        }
    }
    const auto origin = field(finding, "destination_origin");
    const bool separated = !std::ranges::binary_search(component, origin);
    if (finding.contains("unreachable_origin") != separated ||
        (finding.contains("unreachable_origin") && finding.at("unreachable_origin") != origin)) {
        throw InputError("unreachable origin mismatch");
    }
    std::set<std::pair<Text, Text>> seen;
    for (const auto& item : array(finding, "frontier")) {
        const auto kind = field(item, "kind");
        if (kind == "link") {
            const bool up = std::ranges::binary_search(index.up_links, field(item, "link"));
            if (item.at("state") != (up ? "endpoint_unavailable" : "administratively_down") ||
                !seen.emplace(kind, field(item, "link")).second) { throw InputError("invalid frontier link"); }
        } else if (kind != "router" || item.at("state") != "unavailable" ||
                   std::ranges::binary_search(index.available, field(item, "router")) ||
                   !seen.emplace(kind, field(item, "router")).second) {
            throw InputError("invalid frontier router");
        }
    }
}

// Check only evidence retained in v1. Link endpoints and the complete physical
// boundary require the original topology and are verified during simulation.
void validate_witness(const Json& finding, SnapshotIndex& index) {
    const auto& path = array(finding, "path");
    const auto kind = field(finding, "kind");
    const auto origin = field(finding, "destination_origin");
    const bool source_up = std::ranges::binary_search(index.available, field(finding, "source"));
    const bool origin_up = std::ranges::binary_search(index.available, origin);
    if (path.empty() || path.front().at("router") != finding.at("source") ||
        finding.at("ecmp_quantifier") != "all" || finding.at("terminal_reason") != kind ||
        (kind == "source_down") != !source_up || (kind == "destination_down") != (source_up && !origin_up) ||
        ((!source_up || !origin_up) && path.size() != 1)) {
        throw InputError("finding path/source/endpoint mismatch");
    }
    if (kind == "loop") {
        const auto entry = count(finding, "cycle_entry");
        if (entry >= path.size() - 1 || path[entry].at("router") != path.back().at("router")) {
            throw InputError("invalid witness cycle");
        }
    } else if (finding.contains("cycle_entry")) { throw InputError("unexpected witness cycle"); }

    const auto prefix = field(finding, "destination_prefix");
    for (std::size_t i = 0; i < path.size(); ++i) {
        const auto& step = path[i];
        const auto router = field(step, "router");
        const auto* route = index.snapshot.find_route({router, prefix});
        const auto& decision = step.at("route_decision");
        if (route ? (route->at("origin") != origin || decision.at("kind") != route->at("kind") ||
                     decision.at("metric") != route->at("metric"))
                  : (decision.at("kind") != "absent" || decision.contains("metric"))) {
            throw InputError("witness route decision mismatch");
        }
        const bool last = i + 1 == path.size();
        const auto& hop = step.at("next_hop");
        if (hop.contains("action")) {
            if (!last || hop.size() != 1 || hop.at("action") != kind || kind == "link_down" ||
                kind == "next_hop_down" || (kind == "no_route" && route)) {
                throw InputError("invalid witness terminal action");
            }
            continue;
        }
        if (!route || !std::ranges::binary_search(index.available, router)) {
            throw InputError("invalid forwarding router");
        }
        if (!index.has_hop(*route, hop)) { throw InputError("witness next hop missing from route"); }
        const bool link_up = std::ranges::binary_search(index.up_links, field(hop, "link"));
        const bool neighbor_up = std::ranges::binary_search(index.available, field(hop, "neighbor"));
        if ((!last || kind != "incomplete") &&
            hop.at("interface") != hop.at("link").get<std::string>() + "@" + std::string(router)) {
            throw InputError("invalid witness interface");
        }
        if (last) {
            // A failed edge terminates at its outgoing interface, without a successor.
            if (kind != "incomplete" && !((kind == "link_down" && !link_up) ||
                (kind == "next_hop_down" && link_up && !neighbor_up))) {
                throw InputError("invalid witness terminal edge");
            }
        } else if (!link_up || !neighbor_up || hop.at("neighbor") != path[i + 1].at("router")) {
            throw InputError("invalid witness path transition");
        }
    }
    if (kind == "no_route") { validate_partition(finding, index); }
    else if (finding.contains("reachable_component") || finding.contains("unreachable_origin") ||
             finding.contains("frontier")) { throw InputError("unexpected partition evidence"); }
}

using Scopes = std::map<Text, Text>;

Scopes reported_failures(const Json& sweep, std::size_t index) {
    Scopes scopes;
    auto add = [&](Text id, Text scope) {
        if (!scopes.emplace(id, scope).second) { throw InputError("duplicate N-1 requirement outcome"); }
    };
    if (index == 0) {
        for (const auto& id : array(sweep, "baseline_failed_requirements")) {
            add(id.get_ref<const std::string&>(), "baseline");
        }
    } else {
        const auto& entry = sweep.at("cases").at(index - 1);
        for (const auto& id : array(entry, "failed_requirements")) { add(id.get_ref<const std::string&>(), "network"); }
        for (const auto& id : array(entry, "preexisting_failures")) { add(id.get_ref<const std::string&>(), "baseline"); }
        for (const auto& outage : array(entry, "endpoint_outages")) {
            const auto kind = field(outage, "kind");
            if (kind != "source_outage" && kind != "destination_outage") { throw InputError("invalid endpoint outage"); }
            add(field(outage, "assertion_id"), kind);
        }
    }
    return scopes;
}

Text failure_scope(const Json& record, const Json* failure, const Scopes& baseline) {
    const auto& findings = record.at("findings");
    if (findings.empty()) { return "none"; }
    if (!failure) { return "baseline"; }
    if (failure->at("kind") == "router") {
        const auto& finding = findings.front();
        const auto& target = failure->at("target");
        if (finding.at("kind") == "source_down" && finding.at("source") == target) { return "source_outage"; }
        if (finding.at("kind") == "destination_down" && finding.at("destination_origin") == target) {
            return "destination_outage";
        }
    }
    return baseline.contains(field(record, "assertion_id")) ? "baseline" : "network";
}

using Endpoints = std::map<Text, std::tuple<Text, Text, Text, Text>>;

int validate_record(const Json& result, const Json& snapshot, const Json& record,
                    SnapshotIndex& index, Endpoints& endpoints) {
    if (record.at("snapshot_sha256") != snapshot.at("sha256")) {
        throw InputError("assertion snapshot reference mismatch");
    }
    int status = 0;
    for (const auto& finding : array(record, "findings")) {
        const auto kind = field(finding, "kind");
        if (kind != "source_down" && kind != "destination_down" && kind != "no_route" &&
            kind != "link_down" && kind != "next_hop_down" && kind != "loop" && kind != "incomplete") {
            throw InputError("unsupported finding kind");
        }
        if (finding.at("assertion_id") != record.at("assertion_id") ||
            finding.at("snapshot_sha256") != snapshot.at("sha256") ||
            finding.at("scenario_sha256") != result.at("scenario_sha256") ||
            finding.at("event_id") != snapshot.at("event_id") ||
            finding.at("sequence") != snapshot.at("sequence")) {
            throw InputError("finding assertion/snapshot/scenario/event reference mismatch");
        }
        const auto identity = std::tuple{field(finding, "source"), field(finding, "destination"),
                                         field(finding, "destination_prefix"), field(finding, "destination_origin")};
        const auto [it, inserted] = endpoints.emplace(field(record, "assertion_id"), identity);
        if (!inserted && it->second != identity) { throw InputError("assertion endpoints differ across findings"); }
        validate_witness(finding, index);
        status = std::max(status, kind == "incomplete" ? 3 : 1);
    }
    if (status != status_code(field(record, "status"))) { throw InputError("assertion status/findings mismatch"); }
    return status;
}
}  // namespace

void validate_result(ResultDocument& run) {
    const auto& result = run.document;
    const auto exit_code = status_code(field(result, "status"));
    validate_coverage(result, exit_code == 3);
    validate_timeline(run);

    const auto& snapshots = run.snapshots;
    const auto* sweep = result.contains("resilience") ? &result.at("resilience") : nullptr;
    Scopes baseline;
    if (sweep && snapshots.empty() && !reported_failures(*sweep, 0).empty()) {
        throw InputError("N-1 baseline failures without a baseline");
    }
    Endpoints endpoints;
    int status = 0;
    for (std::size_t i = 0; i < snapshots.size(); ++i) {
        const auto& snapshot = *snapshots[i].document;
        const auto* entry = sweep && i ? &sweep->at("cases").at(i - 1) : nullptr;
        const auto* failure = entry ? &entry->at("failure") : nullptr;
        SnapshotIndex index(snapshots[i]);
        if (sweep && i == 0) { validate_plan(snapshot, index, *sweep); }
        if (entry) { validate_route_impacts(snapshots.front().routes, snapshots[i].routes, *entry); }
        Scopes observed;
        for (const auto& [assertion, record] : snapshots[i].assertions) {
            const auto outcome = validate_record(result, snapshot, *record, index, endpoints);
            if (sweep) {
                const auto scope = failure_scope(*record, failure, baseline);
                if (field(*record, "failure_scope") != scope) { throw InputError("N-1 assertion scope mismatch"); }
                if (scope != "none") { observed.emplace(assertion, scope); }
                if (scope == "source_outage" || scope == "destination_outage") {
                    if (record->at("findings").size() != 1) { throw InputError("N-1 endpoint outage mismatch"); }
                    continue;
                }
            } else if (record->contains("failure_scope")) { throw InputError("unexpected assertion failure scope"); }
            status = std::max(status, outcome);
        }
        if (sweep && observed != reported_failures(*sweep, i)) { throw InputError("N-1 requirement summary mismatch"); }
        if (i == 0) { baseline = std::move(observed); }
        else if (!std::ranges::equal(snapshots.front().assertions, snapshots[i].assertions,
                                     [](const auto& a, const auto& b) { return a.first == b.first; })) {
            throw InputError("assertion coverage differs across snapshots");
        }
    }
    if (exit_code != 3 && exit_code != status) { throw InputError("result status/assertion outcomes mismatch"); }
}
}  // namespace routeproof::output::detail
