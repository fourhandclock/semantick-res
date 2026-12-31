#include "reclaim/runtime.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

using namespace reclaim;

namespace {
using Clock = std::chrono::steady_clock;
constexpr std::size_t page_bytes = 4096;

double elapsed_us(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

Bytes make_bytes(std::size_t size, unsigned char value) {
    return Bytes(size, static_cast<std::byte>(value));
}

std::uint64_t checksum(ByteView bytes) {
    std::uint64_t value = 14695981039346656037ULL;
    for (const auto byte : bytes) {
        value ^= std::to_integer<unsigned char>(byte);
        value *= 1099511628211ULL;
    }
    return value;
}

Recipe make_root_recipe(unsigned rounds) {
    return [rounds](std::span<const ByteView> inputs, std::span<std::byte> output) {
        if (!inputs.empty()) throw std::runtime_error("Root recipe unexpectedly received dependencies");
        for (std::size_t i = 0; i < output.size(); ++i) {
            std::uint32_t x = static_cast<std::uint32_t>(i) ^ 0x9e3779b9U;
            for (unsigned r = 0; r < rounds; ++r) {
                x ^= x >> 13U;
                x *= 0x85ebca6bU;
                x ^= x >> 16U;
                x *= 0xc2b2ae35U;
            }
            output[i] = static_cast<std::byte>((x ^ (x >> 8U) ^ (x >> 16U)) & 0xffU);
        }
    };
}

Recipe make_child_recipe(unsigned char salt, unsigned rounds) {
    return [salt, rounds](std::span<const ByteView> inputs, std::span<std::byte> output) {
        if (inputs.size() != 1 || inputs.front().size() != output.size())
            throw std::runtime_error("Child recipe received an invalid dependency view");
        for (std::size_t i = 0; i < output.size(); ++i) {
            const auto base = std::to_integer<unsigned char>(inputs.front()[i]);
            std::uint32_t x = static_cast<std::uint32_t>(base) +
                static_cast<std::uint32_t>(i * 0x45d9f3bU) +
                static_cast<std::uint32_t>(salt) * 0x9e3779b9U;
            for (unsigned r = 0; r < rounds; ++r) {
                x ^= x >> 15U;
                x *= 0x2c1b3c6dU;
                x ^= x >> 12U;
                x *= 0x297a2d39U;
                x ^= x >> 15U;
            }
            output[i] = static_cast<std::byte>((x ^ base ^ salt) & 0xffU);
        }
    };
}

Recipe make_filler_recipe(unsigned char salt) {
    return [salt](std::span<const ByteView> inputs, std::span<std::byte> output) {
        if (!inputs.empty()) throw std::runtime_error("Filler recipe unexpectedly received dependencies");
        for (std::size_t i = 0; i < output.size(); ++i)
            output[i] = static_cast<std::byte>((static_cast<unsigned>(i) * 17U + salt) & 0xffU);
    };
}

template<class Fn>
double median_callback_us(Fn&& fn, Bytes& output, std::size_t samples = 9) {
    std::vector<double> measurements;
    measurements.reserve(samples);
    std::uint64_t sink = 0;
    for (std::size_t i = 0; i < samples; ++i) {
        const auto start = Clock::now();
        fn(std::span<std::byte>(output));
        measurements.push_back(elapsed_us(start));
        sink ^= checksum(output);
    }
    if (sink == 0x123456789abcdef0ULL) std::cerr << "unreachable checksum guard\n";
    std::sort(measurements.begin(), measurements.end());
    return measurements[measurements.size() / 2];
}

struct StorageCalibration {
    double local_read_us = 0.0;  // file read operation only; validation is measured separately
    double local_write_us = 0.0; // preserve transaction: open/write/close/rename
    std::size_t samples = 0;
};

StorageCalibration calibrate_local_storage(std::size_t samples = 11) {
    Runtime runtime;
    Object probe;
    probe.id = "storage-calibration";
    probe.size_bytes = page_bytes;
    probe.local_read_us = 1.0; // enables the local-file recovery route
    runtime.add(probe, make_bytes(page_bytes, 0xA5));

    std::vector<double> reads;
    std::vector<double> writes;
    reads.reserve(samples);
    writes.reserve(samples);
    for (std::size_t i = 0; i < samples; ++i) {
        writes.push_back(runtime.preserve("storage-calibration"));
        runtime.discard("storage-calibration");
        const auto restored = runtime.materialize("storage-calibration", RecoveryKind::LocalRead);
        if (restored.measurements.size() != 1 ||
            restored.measurements.front().step.kind != RecoveryKind::LocalRead)
            throw std::runtime_error("Local-store calibration did not use one local-read step");
        reads.push_back(restored.measurements.front().operation_us);
    }
    auto median_of = [](std::vector<double>& values) {
        std::sort(values.begin(), values.end());
        return values[values.size() / 2];
    };
    return {median_of(reads), median_of(writes), samples};
}

struct Aggregate {
    std::size_t evictions = 0;
    std::size_t bytes_preserved = 0;
    std::size_t preservation_events = 0;
    std::size_t dependency_evictions = 0;
    double selection_us = 0;
    double preservation_us = 0;
    double preserve_open_us = 0;
    double preserve_write_us = 0;
    double preserve_close_us = 0;
    double preserve_rename_us = 0;
    double preserve_other_us = 0;
    double discard_us = 0;
    double bookkeeping_us = 0;
    std::size_t max_transitive_dependents_seen = 0;
    double max_dependent_weight_seen = 0;
    double max_dependency_penalty_us_seen = 0;
    ObjectId max_dependency_penalty_object;

    void add(const EvictionReport& report) {
        for (const auto& event : report.events) {
            ++evictions;
            if (event.action == EvictionAction::PreserveBytes) {
                ++preservation_events;
                bytes_preserved += event.preservation.bytes;
            }
            if (event.transitive_dependents > 0) ++dependency_evictions;
        }
        selection_us += report.selection_us;
        preservation_us += report.preservation_us;
        preserve_open_us += report.preservation_open_us;
        preserve_write_us += report.preservation_write_us;
        preserve_close_us += report.preservation_close_us;
        preserve_rename_us += report.preservation_rename_us;
        preserve_other_us += report.preservation_other_us;
        discard_us += report.discard_us;
        bookkeeping_us += report.bookkeeping_us;
        max_transitive_dependents_seen = std::max(
            max_transitive_dependents_seen, report.max_transitive_dependents_seen);
        max_dependent_weight_seen = std::max(max_dependent_weight_seen,
                                             report.max_dependent_weight_seen);
        if (report.max_dependency_penalty_us_seen > max_dependency_penalty_us_seen) {
            max_dependency_penalty_us_seen = report.max_dependency_penalty_us_seen;
            max_dependency_penalty_object = report.max_dependency_penalty_object;
        }
    }
};

struct Options {
    std::size_t dependents = 24;
    std::size_t budget_pages = 2;
    std::size_t request_rounds = 2;
    std::size_t warm_accesses = 3;
    std::size_t trials = 10;
    std::uint64_t seed = 42;
    double dependency_weight = 0.25;
    std::vector<double> dependency_weights{0.25};
};

std::size_t parse_size(const char* value, const char* name) {
    char* end = nullptr;
    const auto parsed = std::strtoull(value, &end, 10);
    if (!end || *end != '\0' || parsed == 0)
        throw std::invalid_argument(std::string("Invalid ") + name);
    return static_cast<std::size_t>(parsed);
}

Options parse_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--dependents" && i + 1 < argc) options.dependents = parse_size(argv[++i], "dependents");
        else if (arg == "--budget-pages" && i + 1 < argc) options.budget_pages = parse_size(argv[++i], "budget pages");
        else if (arg == "--request-rounds" && i + 1 < argc) options.request_rounds = parse_size(argv[++i], "request rounds");
        else if (arg == "--warm-accesses" && i + 1 < argc) options.warm_accesses = parse_size(argv[++i], "warm accesses");
        else if (arg == "--trials" && i + 1 < argc) options.trials = parse_size(argv[++i], "trials");
        else if (arg == "--seed" && i + 1 < argc) {
            char* end = nullptr;
            options.seed = std::strtoull(argv[++i], &end, 10);
            if (!end || *end != '\0') throw std::invalid_argument("Invalid seed");
        } else if (arg == "--dependency-weight" && i + 1 < argc) {
            char* end = nullptr;
            const double weight = std::strtod(argv[++i], &end);
            if (!end || *end != '\0' || weight < 0.0 || !std::isfinite(weight))
                throw std::invalid_argument("Invalid dependency weight");
            options.dependency_weight = weight;
            options.dependency_weights = {weight};
        } else if (arg == "--dependency-weights" && i + 1 < argc) {
            options.dependency_weights.clear();
            std::string list = argv[++i];
            std::size_t start = 0;
            while (start <= list.size()) {
                const auto comma = list.find(',', start);
                const auto token = list.substr(start, comma == std::string::npos
                    ? std::string::npos : comma - start);
                if (token.empty()) throw std::invalid_argument("Empty dependency weight");
                char* end = nullptr;
                const double weight = std::strtod(token.c_str(), &end);
                if (!end || *end != '\0' || weight < 0.0 || !std::isfinite(weight))
                    throw std::invalid_argument("Invalid dependency weight: " + token);
                if (std::find(options.dependency_weights.begin(), options.dependency_weights.end(), weight)
                    != options.dependency_weights.end())
                    throw std::invalid_argument("Duplicate dependency weight: " + token);
                options.dependency_weights.push_back(weight);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            if (options.dependency_weights.empty())
                throw std::invalid_argument("At least one dependency weight is required");
            options.dependency_weight = options.dependency_weights.front();
        } else if (arg == "--help") {
            std::cout << "Usage: reclaim_policy_bench [--dependents N] [--budget-pages N] "
                         "[--request-rounds N] [--warm-accesses N] [--trials N] [--seed N] "
                         "[--dependency-weight W | --dependency-weights W1,W2,...]\n";
            std::exit(0);
        } else {
            throw std::invalid_argument("Unknown or incomplete argument: " + arg);
        }
    }
    if (options.dependents < 2) throw std::invalid_argument("At least two dependents are required");
    if (options.budget_pages < 2) throw std::invalid_argument("Budget must hold at least two objects");
    if (options.budget_pages >= options.dependents + 1)
        throw std::invalid_argument("Budget must force at least one eviction");
    if (options.dependents > 10000) throw std::invalid_argument("Too many dependents for this experiment");
    return options;
}

const char* action_for(const EvictionReport& report, const ObjectId& id,
                       std::size_t& dependent_count, double& dependent_weight,
                       double& penalty) {
    for (const auto& event : report.events) {
        if (event.object == id) {
            dependent_count = event.transitive_dependents;
            dependent_weight = event.dependent_weight;
            penalty = event.dependency_penalty_us;
            return to_string(event.action);
        }
    }
    // The root may be protected rather than evicted. In this one-root/many-leaf
    // graph it is also the node with the largest transitive dependency penalty.
    // Preserve that diagnostic even when the policy correctly keeps it resident.
    if (report.max_dependency_penalty_object == id) {
        dependent_count = report.max_transitive_dependents_seen;
        dependent_weight = report.max_dependent_weight_seen;
        penalty = report.max_dependency_penalty_us_seen;
    }
    return "not-evicted";
}

void run_one(EvictionPolicy policy, const Options& options, const StorageCalibration& storage,
             std::size_t trial, std::size_t policy_order_index, std::vector<std::string>& rows) {
    const auto setup_start = Clock::now();
    Runtime runtime;
    runtime.set_eviction_policy(policy);
    runtime.set_dependency_penalty_weight(options.dependency_weight);

    // Small but nontrivial deterministic work: the root is cheap to regenerate,
    // while each child is still recipe-backed and shares the root input.
    constexpr unsigned root_rounds = 1;
    constexpr unsigned child_rounds = 2;
    auto root_recipe = make_root_recipe(root_rounds);
    Bytes root_bytes(page_bytes);
    root_recipe({}, root_bytes);
    const auto root_compute = median_callback_us(
        [&](std::span<std::byte> out) { root_recipe({}, out); }, root_bytes);

    Object root;
    root.id = "root";
    root.size_bytes = page_bytes;
    root.compute_us = root_compute;
    root.local_read_us = storage.local_read_us;
    root.local_write_us = storage.local_write_us;
    runtime.add(root, root_bytes, root_recipe);

    std::vector<std::string> child_ids;
    child_ids.reserve(options.dependents);
    double child_compute_sum = 0.0;
    const ByteView root_view(root_bytes);
    for (std::size_t i = 0; i < options.dependents; ++i) {
        const auto id = "child-" + std::to_string(i);
        const auto salt = static_cast<unsigned char>((i % 251U) + 1U);
        auto recipe = make_child_recipe(salt, child_rounds);
        std::array<ByteView, 1> inputs{root_view};
        Bytes child_bytes(page_bytes);
        recipe(inputs, child_bytes);
        const auto compute = median_callback_us(
            [&](std::span<std::byte> out) { recipe(inputs, out); }, child_bytes);
        Object child;
        child.id = id;
        child.size_bytes = page_bytes;
        child.dependencies = {"root"};
        child.compute_us = compute;
        child.local_read_us = storage.local_read_us;
        child.local_write_us = storage.local_write_us;
        runtime.add(std::move(child), std::move(child_bytes), std::move(recipe));
        child_compute_sum += compute;
        child_ids.push_back(id);
    }

    // The dependents are hot, while their shared input is intentionally cold.
    // This is the condition in which recency-only policies may evict a valuable
    // shared dependency before its derived objects are reclaimed.
    for (std::size_t pass = 0; pass < options.warm_accesses; ++pass)
        for (const auto& id : child_ids) (void)runtime.view(id);

    const double setup_us = elapsed_us(setup_start);
    std::mt19937_64 rng(options.seed + static_cast<std::uint64_t>(trial));
    auto request_order = child_ids;
    std::shuffle(request_order.begin(), request_order.end(), rng);

    Aggregate aggregate;
    const auto lifecycle_start = Clock::now();
    const auto initial = runtime.set_memory_budget(options.budget_pages * page_bytes);
    aggregate.add(initial);
    std::size_t initial_evictions = initial.events.size();
    std::size_t initial_root_dependents = 0;
    double initial_root_weight = 0.0;
    double initial_root_penalty = 0.0;
    const char* initial_root_action = action_for(initial, "root", initial_root_dependents,
                                                 initial_root_weight, initial_root_penalty);
    const bool root_evicted_initial = std::string(initial_root_action) != "not-evicted";

    std::size_t requests = 0;
    std::size_t recovered_requests = 0;
    std::size_t recompute_steps = 0;
    std::size_t local_read_steps = 0;
    std::size_t root_recompute_steps = 0;
    double recovery_reports_us = 0.0;
    double recovery_planning_us = 0.0;
    double recovery_snapshot_us = 0.0;
    double recovery_operation_us = 0.0;
    double recovery_validation_us = 0.0;
    double recovery_post_reclaim_us = 0.0;
    double root_recompute_operation_us = 0.0;
    double child_recompute_operation_us = 0.0;
    double local_read_operation_us = 0.0;
    double allocation_churn_us = 0.0;
    std::uint64_t workload_checksum = 0;
    std::size_t churn_counter = 0;

    for (std::size_t round = 0; round < options.request_rounds; ++round) {
        for (const auto& id : request_order) {
            ++requests;
            if (!runtime.resident(id)) {
                ++recovered_requests;
                const auto recovered = runtime.materialize(id);
                recovery_reports_us += recovered.total_us;
                recovery_planning_us += recovered.planning_us;
                recovery_snapshot_us += recovered.snapshot_us;
                recovery_post_reclaim_us += recovered.post_recovery_evictions.total_us;
                for (const auto& measurement : recovered.measurements) {
                    recovery_operation_us += measurement.operation_us;
                    recovery_validation_us += measurement.validation_us;
                    if (measurement.step.kind == RecoveryKind::Recompute) {
                        ++recompute_steps;
                        if (measurement.step.object == "root") {
                            ++root_recompute_steps;
                            root_recompute_operation_us += measurement.operation_us;
                        } else {
                            child_recompute_operation_us += measurement.operation_us;
                        }
                    } else if (measurement.step.kind == RecoveryKind::LocalRead) {
                        ++local_read_steps;
                        local_read_operation_us += measurement.operation_us;
                    }
                }
                aggregate.add(recovered.post_recovery_evictions);
            }
            const auto bytes = runtime.view(id);
            workload_checksum ^= checksum(bytes) +
                static_cast<std::uint64_t>(requests) * 0x9e3779b97f4a7c15ULL;

            // A new short-lived object creates repeatable allocation pressure
            // between dependent-object accesses. This is part of the same trace
            // for every policy, not a special action for any individual policy.
            const auto filler_id = "churn-" + std::to_string(churn_counter);
            const auto salt = static_cast<unsigned char>((churn_counter % 251U) + 1U);
            auto filler_recipe = make_filler_recipe(salt);
            Bytes filler_bytes(page_bytes);
            filler_recipe({}, filler_bytes);
            Object filler;
            filler.id = filler_id;
            filler.size_bytes = page_bytes;
            filler.compute_us = 0.25;
            filler.local_read_us = storage.local_read_us;
            filler.local_write_us = storage.local_write_us;
            const auto allocation_start = Clock::now();
            runtime.add(std::move(filler), std::move(filler_bytes), std::move(filler_recipe));
            allocation_churn_us += elapsed_us(allocation_start);
            aggregate.add(runtime.last_eviction_report());
            ++churn_counter;
        }
    }
    const double lifecycle_us = elapsed_us(lifecycle_start);
    const auto final_resident = runtime.resident_bytes();
    const bool root_final_resident = runtime.resident("root");

    const std::string row =
        std::string(to_string(policy)) + "," + std::to_string(trial) + "," +
        std::to_string(options.dependents) + "," + std::to_string(options.budget_pages) + "," +
        std::to_string(options.request_rounds) + "," + std::to_string(options.warm_accesses) + "," +
        std::to_string(options.seed + static_cast<std::uint64_t>(trial)) + "," +
        std::to_string(policy_order_index) + "," + std::to_string(options.dependency_weight) + "," +
        std::to_string(storage.local_read_us) + "," + std::to_string(storage.local_write_us) + "," +
        std::to_string(storage.samples) + "," + std::to_string(setup_us) + "," + std::to_string(initial.total_us) + "," +
        std::to_string(initial_evictions) + "," + (root_evicted_initial ? "1" : "0") + "," +
        initial_root_action + "," + std::to_string(initial_root_dependents) + "," +
        std::to_string(initial_root_weight) + "," + std::to_string(initial_root_penalty) + "," +
        std::to_string(requests) + "," + std::to_string(recovered_requests) + "," +
        std::to_string(recompute_steps) + "," + std::to_string(local_read_steps) + "," +
        std::to_string(root_recompute_steps) + "," + std::to_string(recovery_reports_us) + "," +
        std::to_string(recovery_planning_us) + "," + std::to_string(recovery_snapshot_us) + "," +
        std::to_string(recovery_operation_us) + "," + std::to_string(recovery_validation_us) + "," +
        std::to_string(recovery_post_reclaim_us) + "," + std::to_string(root_recompute_operation_us) + "," +
        std::to_string(child_recompute_operation_us) + "," + std::to_string(local_read_operation_us) + "," +
        std::to_string(allocation_churn_us) + "," + std::to_string(lifecycle_us) + "," +
        std::to_string(aggregate.evictions) + "," + std::to_string(aggregate.dependency_evictions) + "," +
        std::to_string(aggregate.bytes_preserved) + "," + std::to_string(aggregate.preservation_events) + "," +
        std::to_string(aggregate.selection_us) + "," + std::to_string(aggregate.preservation_us) + "," +
        std::to_string(aggregate.preserve_open_us) + "," + std::to_string(aggregate.preserve_write_us) + "," +
        std::to_string(aggregate.preserve_close_us) + "," + std::to_string(aggregate.preserve_rename_us) + "," +
        std::to_string(aggregate.preserve_other_us) + "," + std::to_string(aggregate.discard_us) + "," + std::to_string(aggregate.bookkeeping_us) + "," +
        std::to_string(aggregate.max_transitive_dependents_seen) + "," +
        std::to_string(aggregate.max_dependent_weight_seen) + "," +
        std::to_string(aggregate.max_dependency_penalty_us_seen) + "," +
        aggregate.max_dependency_penalty_object + "," +
        std::to_string(final_resident) + "," + (root_final_resident ? "1" : "0") + "," +
        std::to_string(workload_checksum) + "," + std::to_string(root_compute) + "," +
        std::to_string(child_compute_sum / static_cast<double>(options.dependents));
    rows.push_back(row);
}

} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = parse_options(argc, argv);
        std::vector<std::string> rows;
        rows.reserve(options.trials * 4 * options.dependency_weights.size());
        const auto storage = calibrate_local_storage();
        std::cerr << "calibrated_local_read_us=" << storage.local_read_us
                  << " calibrated_local_write_us=" << storage.local_write_us
                  << " storage_calibration_samples=" << storage.samples << '\n';
        std::cout << "policy,trial,dependents,budget_pages,request_rounds,warm_accesses,seed,policy_order_index,dependency_weight,local_read_estimate_us,local_write_estimate_us,storage_calibration_samples,setup_us,initial_reclaim_us,initial_evictions,root_evicted_initial,root_action,root_dependents,root_dependent_weight,root_dependency_penalty_us,requests,recovered_requests,recompute_steps,local_read_steps,root_recompute_steps,recovery_reports_us,recovery_planning_us,recovery_snapshot_us,recovery_operation_us,recovery_validation_us,recovery_post_reclaim_us,root_recompute_operation_us,child_recompute_operation_us,local_read_operation_us,allocation_churn_us,lifecycle_us,evictions_total,dependency_evictions,bytes_preserved,preservation_events,selection_us,preservation_us,preserve_open_us,preserve_write_us,preserve_close_us,preserve_rename_us,preserve_other_us,discard_us,bookkeeping_us,max_transitive_dependents_seen,max_dependent_weight_seen,max_dependency_penalty_us_seen,max_dependency_penalty_object,final_resident_bytes,root_final_resident,checksum,root_compute_estimate_us,child_compute_estimate_us\n";
        std::cout << std::setprecision(12);
        const std::array policies{EvictionPolicy::LruPreserve, EvictionPolicy::LruRecompute,
                                  EvictionPolicy::CostAware, EvictionPolicy::DependencyAware};
        for (const double weight : options.dependency_weights) {
            Options weighted_options = options;
            weighted_options.dependency_weight = weight;
            for (std::size_t trial = 0; trial < options.trials; ++trial) {
                auto trial_policies = policies;
                std::mt19937_64 policy_rng(options.seed ^ (0x9e3779b97f4a7c15ULL + trial));
                std::shuffle(trial_policies.begin(), trial_policies.end(), policy_rng);
                for (std::size_t order = 0; order < trial_policies.size(); ++order)
                    run_one(trial_policies[order], weighted_options, storage, trial, order, rows);
            }
        }
        for (const auto& row : rows) std::cout << row << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "policy benchmark failed: " << error.what() << '\n';
        return 1;
    }
}
