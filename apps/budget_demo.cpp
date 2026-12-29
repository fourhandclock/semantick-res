#include "reclaim/runtime.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <span>
#include <string>

using namespace reclaim;

namespace {
Bytes data(std::size_t size, unsigned char value) {
    return Bytes(size, static_cast<std::byte>(value));
}

Recipe generator(unsigned char value) {
    return [value](std::span<const ByteView>, std::span<std::byte> out) {
        std::ranges::fill(out, static_cast<std::byte>(value));
    };
}

void run(EvictionPolicy policy) {
    Runtime runtime;
    auto add = [&](const std::string& id, unsigned char value, double compute,
                   double read, double write) {
        Object object;
        object.id = id;
        object.size_bytes = 4096;
        object.compute_us = compute;
        object.local_read_us = read;
        object.local_write_us = write;
        runtime.add(std::move(object), data(4096, value), generator(value));
    };

    add("A", 0x11, 2.0, 50.0, 5.0);   // cheap to regenerate
    add("B", 0x22, 100.0, 3.0, 2.0);  // expensive to regenerate, cheap to store
    add("C", 0x33, 25.0, 18.0, 4.0);
    add("D", 0x44, 60.0, 12.0, 3.0);

    // Make B recently used so the LRU policies distinguish it from A.
    (void)runtime.view("B");
    runtime.set_eviction_policy(policy);
    const auto report = runtime.set_memory_budget(2 * 4096);

    std::cout << "Policy: " << to_string(policy) << '\n';
    std::cout << "  managed budget: " << report.budget_bytes << " bytes\n";
    std::cout << "  resident payload: " << report.resident_before_bytes << " -> "
              << report.resident_after_bytes << " bytes\n";
    for (const auto& event : report.events) {
        std::cout << "  evicted " << event.object << " via " << to_string(event.action)
                  << " (freed " << event.bytes_freed << " bytes, estimated recovery "
                  << event.estimated_recovery_us << " us, write estimate ";
        if (event.write_cost_known) std::cout << event.estimated_write_us << " us";
        else std::cout << "unknown";
        std::cout << ", dependents " << event.transitive_dependents << ")\n";
    }
    std::cout << "  selection: " << report.selection_us << " us, preservation: "
              << report.preservation_us << " us, total reclaim: " << report.total_us << " us\n\n";
}
}

int main() {
    try {
        run(EvictionPolicy::LruPreserve);
        run(EvictionPolicy::LruRecompute);
        run(EvictionPolicy::CostAware);
        run(EvictionPolicy::DependencyAware);
    } catch (const std::exception& error) {
        std::cerr << "budget demo failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
