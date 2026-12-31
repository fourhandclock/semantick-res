#include "reclaim/runtime.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace reclaim;

namespace {
void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

Bytes filled(std::size_t size, unsigned char value) {
    return Bytes(size, static_cast<std::byte>(value));
}

Recipe fill_recipe(unsigned char value) {
    return [value](std::span<const ByteView>, std::span<std::byte> output) {
        std::ranges::fill(output, static_cast<std::byte>(value));
    };
}

bool equal(ByteView a, const Bytes& b) {
    return std::ranges::equal(a, b);
}

Object metadata(std::string id, double compute, double read, double write) {
    Object object;
    object.id = std::move(id);
    object.size_bytes = 4096;
    object.compute_us = compute;
    object.local_read_us = read;
    object.local_write_us = write;
    return object;
}
}

int main() {
    try {
        // LRU + preserve: oldest object is written locally before its resident
        // payload is released, and can subsequently be restored byte-for-byte.
        {
            Runtime runtime;
            runtime.add(metadata("A", 10.0, 20.0, 5.0), filled(4096, 0x11), fill_recipe(0x11));
            runtime.add(metadata("B", 10.0, 20.0, 5.0), filled(4096, 0x22), fill_recipe(0x22));
            runtime.add(metadata("C", 10.0, 20.0, 5.0), filled(4096, 0x33), fill_recipe(0x33));
            runtime.set_eviction_policy(EvictionPolicy::LruPreserve);
            const auto report = runtime.set_memory_budget(8192);
            require(report.events.size() == 1, "Expected one LRU eviction");
            require(report.events.front().object == "A", "LRU did not evict the oldest object");
            require(report.events.front().action == EvictionAction::PreserveBytes,
                    "LRU-preserve did not preserve bytes");
            require(report.events.front().preservation.bytes == 4096,
                    "Preservation breakdown did not record object size");
            require(report.events.front().preservation.total_us > 0.0,
                    "Preservation breakdown did not record total duration");
            require(report.preservation_us > 0.0 && report.preservation_write_us > 0.0,
                    "Aggregate preservation timings were not recorded");
            require(runtime.resident_bytes() == 8192, "Managed budget was not enforced");
            const auto recovered = runtime.materialize("A", RecoveryKind::LocalRead);
            require(recovered.plan.steps.size() == 1 &&
                    recovered.plan.steps.front().kind == RecoveryKind::LocalRead,
                    "Preserved object did not recover through local storage");
            require(runtime.resident_bytes() <= 8192, "Materialization left budget exceeded");
            require(equal(runtime.view("A"), filled(4096, 0x11)), "Preserved bytes changed");
        }

        // LRU + recompute: the same victim is dropped without retaining a local
        // copy, and is regenerated from its recipe on demand.
        {
            Runtime runtime;
            runtime.add(metadata("A", 2.0, 30.0, 5.0), filled(4096, 0x41), fill_recipe(0x41));
            runtime.add(metadata("B", 2.0, 30.0, 5.0), filled(4096, 0x42), fill_recipe(0x42));
            runtime.add(metadata("C", 2.0, 30.0, 5.0), filled(4096, 0x43), fill_recipe(0x43));
            runtime.set_eviction_policy(EvictionPolicy::LruRecompute);
            const auto report = runtime.set_memory_budget(8192);
            require(report.events.size() == 1 && report.events.front().object == "A",
                    "LRU-recompute selected the wrong victim");
            require(report.events.front().action == EvictionAction::KeepRecipe,
                    "LRU-recompute did not retain the recipe");
            const auto recovered = runtime.materialize("A");
            require(recovered.plan.steps.size() == 1 &&
                    recovered.plan.steps.front().kind == RecoveryKind::Recompute,
                    "Recipe-only object did not recompute");
            require(runtime.resident_bytes() <= 8192, "Recipe materialization left budget exceeded");
            require(equal(runtime.view("A"), filled(4096, 0x41)), "Recomputed bytes changed");
        }

        // Cost-aware selection: A is cheap to regenerate; B is expensive to
        // regenerate but cheap to preserve and read. One page must be evicted.
        {
            Runtime runtime;
            runtime.add(metadata("A", 2.0, 50.0, 5.0), filled(4096, 0x51), fill_recipe(0x51));
            runtime.add(metadata("B", 100.0, 3.0, 2.0), filled(4096, 0x52), fill_recipe(0x52));
            runtime.set_eviction_policy(EvictionPolicy::CostAware);
            const auto report = runtime.set_memory_budget(4096);
            require(report.events.size() == 1, "Cost-aware policy should evict one object");
            require(report.events.front().object == "A", "Cost-aware policy did not choose cheaper recovery");
            require(report.events.front().action == EvictionAction::KeepRecipe,
                    "Cost-aware policy did not choose recomputation for A");
        }

        // Cost-aware preservation: the cheapest valid recovery for B is local
        // storage once its estimated preservation cost is included.
        {
            Runtime runtime;
            runtime.add(metadata("B", 100.0, 3.0, 2.0), filled(4096, 0x62), fill_recipe(0x62));
            runtime.add(metadata("C", 100.0, 30.0, 10.0), filled(4096, 0x63), fill_recipe(0x63));
            runtime.set_eviction_policy(EvictionPolicy::CostAware);
            const auto report = runtime.set_memory_budget(4096);
            require(report.events.size() == 1 && report.events.front().object == "B",
                    "Cost-aware preservation selected wrong victim");
            require(report.events.front().action == EvictionAction::PreserveBytes,
                    "Cost-aware policy did not preserve expensive-to-recompute B");
            const auto recovered = runtime.materialize("B");
            require(recovered.plan.steps.size() == 1 &&
                    recovered.plan.steps.front().kind == RecoveryKind::LocalRead,
                    "B was not restored from its preserved copy");
            require(equal(runtime.view("B"), filled(4096, 0x62)), "B data changed");
        }

        // Dependency-aware selection penalizes evicting a node used by multiple
        // descendants, preferring an otherwise equivalent leaf object.
        {
            Runtime runtime;
            runtime.add(metadata("A", 10.0, 8.0, 1.0), filled(4096, 0x71), fill_recipe(0x71));
            runtime.add(metadata("B", 10.0, 8.0, 1.0), filled(4096, 0x72), fill_recipe(0x72));
            const auto derive = [](unsigned char salt) {
                return [salt](std::span<const ByteView> inputs, std::span<std::byte> out) {
                    if (inputs.size() != 1 || inputs.front().size() != out.size())
                        throw std::runtime_error("Unexpected dependency shape");
                    for (std::size_t i = 0; i < out.size(); ++i)
                        out[i] = inputs.front()[i] ^ static_cast<std::byte>(salt);
                };
            };
            auto c = metadata("C", 10.0, 8.0, 1.0);
            c.dependencies = {"A"};
            auto c_bytes = filled(4096, 0x71);
            for (auto& byte : c_bytes) byte ^= std::byte{0x02};
            runtime.add(c, std::move(c_bytes), derive(0x02));
            auto d = metadata("D", 10.0, 8.0, 1.0);
            d.dependencies = {"A"};
            auto d_bytes = filled(4096, 0x71);
            for (auto& byte : d_bytes) byte ^= std::byte{0x03};
            runtime.add(d, std::move(d_bytes), derive(0x03));
            runtime.set_eviction_policy(EvictionPolicy::DependencyAware);
            const auto report = runtime.set_memory_budget(12288);
            require(report.events.size() == 1, "Dependency-aware policy should evict one object");
            require(report.events.front().object == "B",
                    "Dependency-aware policy evicted a shared dependency instead of the leaf");
            require(report.events.front().transitive_dependents == 0,
                    "Leaf object should have no transitive dependents");
        }

        // A shared dependency with many recently used descendants should be
        // selected by CostAware (cheap direct recovery) but protected by the
        // DependencyAware heuristic. This exercises non-zero dependency weight.
        {
            constexpr std::size_t fanout = 16;
            Runtime cost_aware;
            Runtime dependency_aware;

            auto install_graph = [](Runtime& runtime) {
                runtime.add(metadata("root", 5.0, 1.0, 1000.0), filled(4096, 0x5a),
                            fill_recipe(0x5a));
                for (std::size_t i = 0; i < fanout; ++i) {
                    const auto id = "child-" + std::to_string(i);
                    const auto salt = static_cast<unsigned char>(i + 1);
                    auto child = metadata(id, 10.0, 1.0, 1000.0);
                    child.dependencies = {"root"};
                    auto expected = filled(4096, 0x5a);
                    for (auto& byte : expected) byte ^= static_cast<std::byte>(salt);
                    runtime.add(std::move(child), std::move(expected),
                        [salt](std::span<const ByteView> inputs, std::span<std::byte> output) {
                            if (inputs.size() != 1 || inputs.front().size() != output.size())
                                throw std::runtime_error("Unexpected fanout recipe input");
                            for (std::size_t j = 0; j < output.size(); ++j)
                                output[j] = inputs.front()[j] ^ static_cast<std::byte>(salt);
                        });
                }
                // Make the descendants recently/frequently used while leaving
                // their shared root cold from the application's perspective.
                for (int pass = 0; pass < 3; ++pass)
                    for (std::size_t i = 0; i < fanout; ++i)
                        (void)runtime.view("child-" + std::to_string(i));
            };

            install_graph(cost_aware);
            install_graph(dependency_aware);
            cost_aware.set_eviction_policy(EvictionPolicy::CostAware);
            dependency_aware.set_eviction_policy(EvictionPolicy::DependencyAware);

            const auto budget = (fanout) * 4096; // one object must be evicted
            const auto cost_report = cost_aware.set_memory_budget(budget);
            const auto dependency_report = dependency_aware.set_memory_budget(budget);

            require(cost_report.events.size() == 1 && cost_report.events.front().object == "root",
                    "Cost-aware baseline should evict the cheap shared root");
            require(cost_report.events.front().transitive_dependents == fanout,
                    "Shared root dependent count was not recorded");
            require(dependency_report.events.size() == 1 &&
                    dependency_report.events.front().object != "root",
                    "Dependency-aware policy should protect the shared root");
            require(dependency_report.events.front().transitive_dependents == 0,
                    "Dependency-aware policy should select a leaf in this workload");
            require(dependency_report.max_dependency_penalty_us_seen > 0.0,
                    "Dependency-aware planner did not calculate a dependency penalty");
            require(dependency_report.max_dependency_penalty_object == "root",
                    "Dependency-aware planner did not identify the shared root as penalized");
            require(dependency_report.max_transitive_dependents_seen >= fanout,
                    "Dependency-aware diagnostics missed the shared descendants");
            require(dependency_aware.resident("root"),
                    "Dependency-aware policy did not retain the shared root");
            require(!cost_aware.resident("root"),
                    "Cost-aware baseline unexpectedly retained the shared root");
        }

        // An active budget also applies to new managed allocations.
        {
            Runtime runtime;
            runtime.set_eviction_policy(EvictionPolicy::LruPreserve);
            (void)runtime.set_memory_budget(8192);
            runtime.add(metadata("first", 10.0, 20.0, 5.0), filled(4096, 0x31), fill_recipe(0x31));
            runtime.add(metadata("second", 10.0, 20.0, 5.0), filled(4096, 0x32), fill_recipe(0x32));
            runtime.add(metadata("third", 10.0, 20.0, 5.0), filled(4096, 0x33), fill_recipe(0x33));
            require(runtime.resident_bytes() <= 8192, "Admission exceeded active budget");
            require(!runtime.resident("first"), "Admission did not reclaim the oldest object");
        }

        // A budget request must fail rather than destroy an object for which no
        // recovery path exists.
        {
            Runtime runtime;
            runtime.add(Object{.id="fixed", .size_bytes=4096}, filled(4096, 0x7f));
            (void)runtime.set_memory_budget(4096);
            bool failed = false;
            try { (void)runtime.set_memory_budget(0); }
            catch (const std::runtime_error&) { failed = true; }
            require(failed, "Unrecoverable object should not be evicted");
            require(runtime.resident("fixed"), "Failed budget request lost unrecoverable data");
            require(runtime.memory_budget() == std::optional<std::size_t>{4096},
                    "Failed budget change should restore the previous budget setting");
        }

        // If a later dependency fails during a multi-step recovery, previously
        // restored dependencies should be reclaimed again so the managed pool
        // does not remain over budget. The callback is deliberately made to
        // fail after registration to exercise the executor's failure path.
        {
            Runtime runtime;
            auto fail_b = std::make_shared<bool>(false);
            runtime.set_eviction_policy(EvictionPolicy::LruRecompute);
            runtime.add(metadata("A", 2.0, 30.0, 5.0), filled(4096, 0x11), fill_recipe(0x11));
            runtime.add(metadata("B", 2.0, 30.0, 5.0), filled(4096, 0x22),
                [fail_b](std::span<const ByteView>, std::span<std::byte> output) {
                    if (*fail_b) throw std::runtime_error("injected reconstruction failure");
                    std::ranges::fill(output, std::byte{0x22});
                });
            Object c;
            c.id = "C";
            c.size_bytes = 1024; // The requested target must fit the budget.
            c.compute_us = 4.0;
            c.local_read_us = 40.0;
            c.local_write_us = 5.0;
            c.dependencies = {"A", "B"};
            Bytes expected(1024);
            for (std::size_t i = 0; i < expected.size(); ++i)
                expected[i] = std::byte{static_cast<unsigned char>(0x11 ^ 0x22)};
            runtime.add(c, expected,
                [](std::span<const ByteView> inputs, std::span<std::byte> output) {
                    if (inputs.size() != 2) throw std::runtime_error("Unexpected dependencies");
                    for (std::size_t i = 0; i < output.size(); ++i)
                        output[i] = inputs[0][i] ^ inputs[1][i];
                });
            // Make C the oldest object so the 1 KiB budget evicts C first,
            // followed by both 4 KiB dependencies. C itself still fits the
            // budget and can therefore be requested for recovery.
            (void)runtime.view("A");
            (void)runtime.view("B");
            (void)runtime.set_memory_budget(1024);
            require(runtime.resident_bytes() == 0, "Budget did not evict all three objects");
            *fail_b = true;
            bool failed = false;
            try { (void)runtime.materialize("C"); }
            catch (const std::runtime_error&) { failed = true; }
            require(failed, "Injected dependency failure was not propagated");
            require(runtime.resident_bytes() <= 1024,
                    "Failed recovery left previously materialized dependencies over budget");
        }

        std::cout << "All budget and eviction tests passed.\n";
    } catch (const std::exception& error) {
        std::cerr << "BUDGET TEST FAILED: " << error.what() << '\n';
        return 1;
    }
}
