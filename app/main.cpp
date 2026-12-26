#include "routeproof/input/scenario_loader.hpp"
#include "routeproof/version.hpp"
#include "routeproof/output/baseline.hpp"
#include "routeproof/output/comparison.hpp"
#include "routeproof/output/human.hpp"
#include <chrono>
#include "routeproof/output/simulation.hpp"
#include "routeproof/bench/measurement.hpp"
#include "utf8.hpp"
#include <filesystem>
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include <iostream>
#include <string>
#include <string_view>
#include <system_error>

namespace {

void write_artifact(const std::filesystem::path& path, const std::string& content) {
    // O_EXCL rejects every existing directory entry, including dangling
    // symlinks, and closes the race between an existence check and creation.
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (descriptor < 0) {
        if (errno == EEXIST) {
            throw std::runtime_error("output artifact already exists; use a fresh output directory");
        }
        throw std::system_error(errno, std::generic_category(), "output artifact create failed");
    }
    try {
        const auto write_all = [&](const std::string_view bytes) {
            std::size_t offset = 0;
            while (offset < bytes.size()) {
                const auto count = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
                if (count < 0 && errno == EINTR) { continue; }
                if (count <= 0) {
                    throw std::system_error(count < 0 ? errno : EIO, std::generic_category(),
                                            "output artifact write failed");
                }
                offset += static_cast<std::size_t>(count);
            }
        };
        write_all(content);
        write_all("\n");
    } catch (...) {
        ::close(descriptor);
        throw;
    }
    if (::close(descriptor) != 0) {
        throw std::system_error(errno, std::generic_category(), "output artifact close failed");
    }
}

std::string escape_output(const std::string_view text) {
    constexpr char hex[] = "0123456789abcdef";
    std::string escaped;
    for (std::size_t index = 0U; index < text.size(); ++index) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte == '\\') {
            escaped += "\\\\";
        } else if (byte == '\n') {
            escaped += "\\n";
        } else if (byte == '\r') {
            escaped += "\\r";
        } else if (byte == '\t') {
            escaped += "\\t";
        } else {
            const auto width = byte < 0x80U ? 1U : routeproof::detail::utf8_width(text.substr(index));
            if (width == 0 || byte < 0x20U || byte == 0x7fU) {
                escaped += "\\x";
                escaped += hex[byte >> 4U];
                escaped += hex[byte & 0x0fU];
            } else if (byte == 0xc2U && static_cast<unsigned char>(text[index + 1U]) <= 0x9fU) {
                const auto control = static_cast<unsigned char>(text[++index]);
                escaped += "\\u00";
                escaped += hex[control >> 4U];
                escaped += hex[control & 0x0fU];
            } else {
                escaped.append(text.substr(index, width));
                index += width - 1U;
            }
        }
    }
    return escaped;
}

void print_help(std::ostream& output) {
    output << "RouteProof " << routeproof::version << "\n"
           << "Usage: routeproof COMMAND [ARGS...] | --help | --version\n\n"
           << "Commands:\n"
           << "  validate FILE              Validate and summarize a scenario\n"
           << "  validate FILE --normalized Print canonical normalized scenario JSON\n"
           << "  routes FILE [--timing]      Print baseline routes; optional timing JSON on stderr\n"
           << "  routes FILE --from ROUTER --to IPv4  Show baseline costs and next-hop choices\n"
           << "  simulate FILE --out DIR    Replay events and check all ECMP branches\n"
           << "  n-1 FILE --out DIR         Test independent link/router failures from baseline\n"
           << "  explain RESULT --assertion ID  Explain recorded failures\n"
           << "  explain RESULT --first     Diagnose the first issue without an assertion ID\n"
           << "  compare BEFORE AFTER [--from ID] [--to ID] [--scenarios]\n"
           << "                              Compare snapshots (baseline by default)\n"
           << "  summary RESULT [--human]   Summarize completed snapshots as JSON or readable text\n";
    output << "  bench-sample FILE --out DIR     Instrument one scenario (harness worker)\n"
           << "\nSource benchmark tooling: python3 tools/run.py bench --help\n";
}

int finish_stdout(int exit_code = 0) {
    if (!std::cout.flush()) {
        std::cerr << "routeproof: could not write report to stdout\n";
        return 3;
    }
    return exit_code;
}

void print_version(std::ostream& output) {
    output << "RouteProof " << routeproof::version << "\n"
           << "model: " << routeproof::model_id << "\n"
           << "scenario schema: " << routeproof::scenario_schema_version << "\n"
           << "result schema: " << routeproof::result_schema_version << "\n";
}

template <typename Command>
int run_checked(const char* failure, int failure_code, Command run) {
    try {
        return run();
    } catch (const routeproof::input::InputError& error) {
        std::cerr << "routeproof: " << escape_output(error.what()) << '\n';
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "routeproof: " << failure << ": " << escape_output(error.what()) << '\n';
        return failure_code;
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc == 2 && std::string_view{argv[1]} == "--version") {
        print_version(std::cout);
        return finish_stdout();
    }

    if (argc == 2 && std::string_view{argv[1]} == "--help") {
        print_help(std::cout);
        return finish_stdout();
    }

    if (argc == 1) {
        print_help(std::cerr);
        return 2;
    }

    const std::string_view command = argv[1];
    if (command == "bench") {
        std::cerr << "routeproof: bench is source tooling; use python3 tools/run.py bench, or "
                     "python3 tools/bench/run.py --binary /path/to/routeproof\n";
        return 2;
    }
    if (argc == 4 && ((command == "explain" && std::string_view{argv[3]} == "--first") ||
                      (command == "summary" && std::string_view{argv[3]} == "--human"))) {
        return run_checked("report incomplete", 3, [&] {
            using routeproof::output::ReportView;
            const auto report = routeproof::output::describe_result(argv[2],
                command == "summary" ? ReportView::summary : ReportView::first_failure);
            std::cout << report.text;
            return finish_stdout(report.exit_code);
        });
    }
    if (command == "compare" || command == "summary") {
        const bool compare = command == "compare";
        if (compare ? argc < 4 : argc != 3) { print_help(std::cerr); return 2; }
        std::string_view from, to;
        bool scenarios = false;
        for (int i = 4; i < argc; ++i) {
            const std::string_view option = argv[i];
            if (option == "--scenarios" && !scenarios) { scenarios = true; continue; }
            auto& selector = option == "--from" ? from : to;
            if ((option != "--from" && option != "--to") || !selector.empty() ||
                i + 1 == argc || std::string_view{argv[i + 1]}.empty() || std::string_view{argv[i + 1]}.starts_with("--")) {
                print_help(std::cerr); return 2;
            }
            selector = argv[++i];
        }
        return run_checked("report incomplete", 3, [&] {
            const auto report = compare ? routeproof::output::compare(argv[2], argv[3],
                from.empty() ? "baseline" : from, to.empty() ? "baseline" : to, scenarios)
                : routeproof::output::summarize(argv[2]);
            std::cout << report.json;
            return finish_stdout(report.exit_code);
        });
    }
    if (command == "simulate" || command == "n-1" || command == "explain" || command == "bench-sample") {
        const bool instrument = command == "bench-sample";
        const bool single_failures = command == "n-1";
        const bool simulate = command != "explain";
        if (argc != 5 || std::string_view{argv[3]} != (simulate ? "--out" : "--assertion")) {
            print_help(std::cerr); return 2;
        }
        return run_checked("operation incomplete", 3, [&] {
            if (!simulate) {
                const auto explanation = routeproof::output::explain(argv[2], argv[4]);
                std::cout << explanation.json;
                return finish_stdout(explanation.exit_code);
            }
            const auto loaded = routeproof::input::load_scenario(argv[2]);
            const auto loaded_rss = instrument ? routeproof::bench::steady_rss_bytes() : 0;
            routeproof::output::SimulationMetrics metrics;
            const auto start = std::chrono::steady_clock::now();
            const auto result = single_failures ? routeproof::output::n_minus_one(loaded)
                : routeproof::output::simulate(loaded, {}, instrument ? &metrics : nullptr);
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count();
            const std::filesystem::path directory(argv[4]);
            std::filesystem::create_directories(directory);
            auto write = [&](const char* name, const std::string& content) {
                write_artifact(directory / name, content);
            };
            const auto occupied = [&](const char* name) {
                return std::filesystem::symlink_status(directory / name).type() != std::filesystem::file_type::not_found;
            };
            if (occupied("result.json") || occupied("run.json") || (instrument && occupied("sample.json"))) {
                throw std::runtime_error("output artifacts already exist; use a fresh output directory");
            }
            write("run.json", routeproof::output::run_manifest(loaded, result, argv[2], elapsed));
            write("result.json", result.json);
            if (instrument) { write("sample.json", routeproof::bench::sample_manifest(loaded, result, metrics, loaded_rss, elapsed)); }
            if (!instrument && loaded.topology.scenario.assertions.empty()) {
                std::cerr << "routeproof: no reachability requirements declared. Inspect route changes separately.\n";
            }
            if (single_failures) {
                const auto& summary = result.summary;
                std::cout << "N-1: " << summary.status << "; "
                          << (summary.completed_snapshots ? summary.completed_snapshots - 1 : 0)
                          << '/' << summary.requested_cases << " failures tested\n"
                          << "baseline requirement failures: " << summary.baseline_requirement_failures
                          << "; network requirement failures: " << summary.network_requirement_failures
                          << "; endpoint outages: " << summary.endpoint_outages
                          << "; ECMP redundancy reductions: " << summary.redundancy_reductions << '\n';
            }
            std::cout << "result: " << escape_output((directory / "result.json").string()) << '\n';
            return finish_stdout(result.exit_code);
        });
    }

    if (command == "routes" || command == "validate") {
        const bool routes = command == "routes";
        const bool selection = routes && argc == 7 && std::string_view{argv[3]} == "--from" &&
                               std::string_view{argv[5]} == "--to";
        if ((argc != 3 && argc != 4 && !selection) ||
            (argc == 4 && std::string_view{argv[3]} != (routes ? "--timing" : "--normalized"))) {
            print_help(std::cerr);
            return 2;
        }
        return run_checked(routes ? "baseline calculation incomplete" : "validation failed", routes ? 3 : 2, [&] {
            const auto loaded = routeproof::input::load_scenario(argv[2]);
            if (selection) {
                in_addr address{};
                if (::inet_pton(AF_INET, argv[6], &address) != 1 ||
                    routeproof::model::IPv4Address{ntohl(address.s_addr)}.to_string() != argv[6]) {
                    throw routeproof::input::InputError("expected a canonical IPv4 destination");
                }
                std::cout << routeproof::output::describe_route(loaded.topology, argv[4], {ntohl(address.s_addr)});
                return finish_stdout();
            }
            if (routes) {
                const auto state = routeproof::spf::initial_state(loaded.topology);
                const auto start = std::chrono::steady_clock::now();
                const auto tables = routeproof::forwarding::compute(loaded.topology, state);
                const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count();
                std::cout << routeproof::output::baseline_json(loaded, state, tables) << '\n';
                if (argc == 4) {
                    std::cerr << "{\"baseline_compute_ns\":" << elapsed << "}\n";
                }
                return finish_stdout();
            }
            if (argc == 4) {
                std::cout << loaded.normalized_json << '\n';
                return finish_stdout();
            }
            std::cout << "valid\n"
                      << "name: " << escape_output(loaded.topology.scenario.name) << '\n'
                      << "model: " << routeproof::model_id << '\n'
                      << "schema_version: " << routeproof::scenario_schema_version << '\n'
                      << "routers: " << loaded.topology.scenario.routers.size() << '\n'
                      << "links: " << loaded.topology.scenario.links.size() << '\n'
                      << "prefixes: " << loaded.topology.scenario.prefixes.size() << '\n'
                      << "events: " << loaded.topology.scenario.events.size() << '\n'
                      << "assertions: " << loaded.topology.scenario.assertions.size() << '\n'
                      << "scenario_sha256: " << loaded.scenario_sha256 << '\n';
            return finish_stdout();
        });
    }

    std::cerr << "routeproof: command not implemented: " << escape_output(command) << '\n';
    return 3;
}
