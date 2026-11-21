#include "reclaim/planner.hpp"

#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>

int main(int argc, char** argv) {
    try {
        const double rtt = argc > 1 ? std::stod(argv[1]) : 2000.0;
        reclaim::SemanticRegistry registry;
        registry.add({.id = "X@1", .size_bytes = 4096, .resident = true});
        registry.add({.id = "A@1", .size_bytes = 4096, .dependencies = {"X@1"},
                      .compute_us = 4000.0});
        registry.add({.id = "B@1", .size_bytes = 4096, .dependencies = {"A@1"},
                      .compute_us = 3000.0, .decompress_us = 300.0});
        registry.add({.id = "C@1", .size_bytes = 4096, .dependencies = {"B@1"},
                      .compute_us = 200.0, .remote_server_us = 50.0});

        const reclaim::NetworkConditions network{.rtt_us = rtt,
                                                  .bandwidth_bytes_per_us = 100.0};
        const auto plan = reclaim::RecoveryPlanner(registry).plan("C@1", network);
        std::cout << "Network RTT: " << rtt << " us\n";
        for (const auto& step : plan.steps)
            std::cout << "  " << step.object << " via " << reclaim::to_string(step.kind)
                      << " (" << step.estimated_us << " us)\n";
        std::cout << "Estimated recovery: " << std::fixed << std::setprecision(2)
                  << plan.estimated_total_us << " us\n";
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << '\n';
        return EXIT_FAILURE;
    }
}
