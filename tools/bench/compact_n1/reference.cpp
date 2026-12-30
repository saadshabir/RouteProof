// Offline size experiment only. Produce a full v1 reference for the frozen
// ring-64 sweep even when the normal CLI stops at its output limit.
#include "routeproof/output/simulation.hpp"
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2) { return 2; }
    try {
        const auto loaded = routeproof::input::load_scenario(argv[1]);
        routeproof::output::SimulationLimits limits;
        limits.max_output_bytes = 128U * 1024U * 1024U;
        const auto result = routeproof::output::n_minus_one(loaded, limits);
        if (result.exit_code == 3) {
            std::cerr << "Full reference incomplete\n";
            return 3;
        }
        std::cout << result.json << '\n';
        return std::cout.flush() ? 0 : 3;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
