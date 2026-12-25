#include "result_document.hpp"
#include "baseline_document.hpp"
#include "sha256.hpp"
#include "routeproof/input/scenario_loader.hpp"
#include "routeproof/version.hpp"

#include <fstream>
#include <utility>
#include <vector>

namespace routeproof::output::detail {
using Json = nlohmann::json;
namespace {
// The callback DOM parser scans the parent for discarded values after every
// object. Build through SAX instead, checking decoded keys on insertion.
class ResultParser final : public nlohmann::json_sax<Json> {
    Json result;
    std::vector<Json*> parents;
    Json* member = nullptr;  // Set by key() for the very next value.

    // Match the original callback depth: root zero, keys and values one
    // level deeper than their containing object or array.
    void check_depth() const {
        if (parents.size() > 128) { throw input::InputError("result nesting budget exceeded"); }
    }

    // A parent array only grows between siblings, after the previous child
    // and all its descendants have been popped from the stack.
    Json& append(Json value) {
        check_depth();
        if (parents.empty()) { return result = std::move(value); }
        if (parents.back()->is_array()) { return parents.back()->emplace_back(std::move(value)); }
        auto& slot = *member;
        member = nullptr;
        slot = std::move(value);
        return slot;
    }

public:
    Json parse(const std::string& content) {
        if (!Json::sax_parse(content, this)) { throw input::InputError("invalid result JSON"); }
        return std::move(result);
    }

    bool null() override { append(nullptr); return true; }
    bool boolean(bool value) override { append(value); return true; }
    bool number_integer(number_integer_t value) override { append(value); return true; }
    bool number_unsigned(number_unsigned_t value) override { append(value); return true; }
    bool number_float(number_float_t value, const string_t&) override { append(value); return true; }
    bool string(string_t& value) override { append(std::move(value)); return true; }
    bool binary(binary_t& value) override { append(std::move(value)); return true; }
    bool start_object(std::size_t) override { parents.push_back(&append(Json::object())); return true; }
    bool start_array(std::size_t) override { parents.push_back(&append(Json::array())); return true; }
    bool end_object() override { parents.pop_back(); return true; }
    bool end_array() override { parents.pop_back(); return true; }
    bool key(string_t& name) override {
        check_depth();
        auto [it, inserted] = parents.back()->emplace(std::move(name), nullptr);
        if (!inserted) { throw input::InputError("duplicate result JSON key"); }
        member = &it.value();
        return true;
    }
    bool parse_error(std::size_t, const string_t&, const Json::exception& error) override {
        throw input::InputError(std::string("invalid result JSON: ") + error.what());
    }
};
}  // namespace

using routeproof::detail::sha256_hex;
std::string digest(const Json& value) { return sha256_hex({value.dump()}); }
std::string digest_with_array(const Json& document, std::string_view field, std::string_view array,
                              std::string& surrounding_fields) {
    surrounding_fields.clear();
    const auto offset = append_with_array(surrounding_fields, document, field, {});
    const std::string_view fields = surrounding_fields;
    return sha256_hex({fields.substr(0, offset), array, fields.substr(offset)});
}

ResultDocument read_result(const std::filesystem::path& file) {
    std::ifstream stream(file, std::ios::binary);
    if (!stream) { throw input::InputError("cannot read result file"); }
    std::string content;
    char buffer[8192];
    while (stream.read(buffer, sizeof(buffer)) || stream.gcount() != 0) {
        if (content.size() + static_cast<std::size_t>(stream.gcount()) > 64U * 1024U * 1024U) {
            throw input::InputError("result input byte budget exceeded");
        }
        content.append(buffer, static_cast<std::size_t>(stream.gcount()));
    }
    if (stream.bad()) { throw input::InputError("result read failed"); }
    if (content.find('\0') != std::string::npos) { throw input::InputError("invalid result JSON: raw NUL byte"); }
    try {
        auto result = ResultParser{}.parse(content);
        if (result.at("schema_version") != 1 || result.at("model") != model_id) {
            throw input::InputError("unsupported result schema/model");
        }
        const bool single_failures = result.contains("analysis_mode");
        if ((single_failures && result.at("analysis_mode") != "n-1") ||
            single_failures != result.contains("resilience")) {
            throw input::InputError("unsupported result analysis mode");
        }
        const auto hash = result.at("canonical_sha256").get<std::string>();
        if (!result.at("assertions").is_array()) { throw input::InputError("result assertions must be an array"); }
        // Strip and restore the digest fields in place to avoid copying a
        // potentially large retained history just to verify its projection.
        result.erase("canonical_sha256");
        for (auto& record : result.at("assertions")) {
            for (auto& finding : record.at("findings")) {
                if (finding.at("result_sha256") != hash) { throw input::InputError("finding result digest mismatch"); }
                finding.erase("result_sha256");
            }
        }
        if (digest(result) != hash) { throw input::InputError("canonical result digest mismatch"); }
        result["canonical_sha256"] = hash;
        for (auto& record : result.at("assertions")) {
            for (auto& finding : record.at("findings")) { finding["result_sha256"] = hash; }
        }
        std::string surrounding_fields;
        for (const auto& snapshot : array(result, "snapshots")) {
            const auto snapshot_hash = field(snapshot, "sha256");
            Json physical{{"available_routers", snapshot.at("available_routers")},
                {"administratively_up_links", snapshot.at("administratively_up_links")}, {"routes", nullptr}};
            if (digest_with_array(physical, "routes", snapshot.at("routes").dump(), surrounding_fields) != snapshot_hash) {
                throw input::InputError("snapshot digest mismatch");
            }
        }
        ResultDocument run(std::move(result));
        validate_result(run);
        return run;
    } catch (const Json::exception& error) {
        throw input::InputError(std::string("invalid result JSON: ") + error.what());
    }
}
}  // namespace routeproof::output::detail
