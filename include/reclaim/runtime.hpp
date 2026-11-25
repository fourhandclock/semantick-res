#pragma once

#include "reclaim/planner.hpp"
#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>
#include <unordered_map>

namespace reclaim {
using Bytes = std::vector<std::byte>;
using ByteView = std::span<const std::byte>;
using Recipe = std::function<void(std::span<const ByteView>, std::span<std::byte>)>;

struct StepMeasurement {
    RecoveryStep step;
    double operation_us = 0;
    double validation_us = 0;
};
enum class ValidationMode { Strict, TrustedRecipe };

struct RecoveryReport {
    RecoveryPlan plan;
    std::vector<StepMeasurement> measurements;
    double planning_us = 0;
    double snapshot_us = 0;
    double search_us = 0; // excludes registry validation
    PlannerStats planner_stats;
    double total_us = 0;
};

// Single-threaded experiment runtime. Views are borrowed until discard/destruction.
// Recipes must be deterministic, side-effect-free, and use only declared inputs
// and immutable scalar captures. They must not retain borrowed views.
class Runtime {
public:
    explicit Runtime(std::filesystem::path backing_root = std::filesystem::temp_directory_path(),
                     ValidationMode validation = ValidationMode::Strict);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    // Dependencies must already exist. Costs are supplied estimates, not timings.
    // Only local read and recompute are supported by the actual executor.
    void add(Object metadata, Bytes bytes, Recipe recipe = {});
    double preserve(const ObjectId& id); // actual file-write duration (not durable fsync)
    void discard(const ObjectId& id);
    RecoveryReport materialize(const ObjectId& id,
                               std::optional<RecoveryKind> force_target = std::nullopt);
    // Learning is opt-in. First observation replaces the initial estimate;
    // subsequent observations use an EWMA of operation + validation latency.
    void set_planner(PlannerKind kind) noexcept { planner_ = kind; }
    void set_learning(bool enabled) noexcept { learning_ = enabled; }
    // Outside the timed recovery: warm the file or request cache eviction.
    // Cold is advisory, not a guarantee of a physical storage read.
    void prepare_local_read(const ObjectId& id, bool cold);
    ByteView view(const ObjectId& id) const;
    bool resident(const ObjectId& id) const;
    std::size_t resident_bytes() const;
    SemanticRegistry snapshot() const;
private:
    struct Entry {
        Object metadata;
        std::optional<Bytes> bytes;
        Recipe recipe;
        std::filesystem::path file;
        bool saved = false;
        std::uint64_t fingerprint = 0;
        std::size_t compute_samples = 0, read_samples = 0;
    };
    static std::uint64_t fingerprint(ByteView data);
    SemanticRegistry snapshot_without(const ObjectId* missing, const ObjectId* target = nullptr,
                                      std::optional<RecoveryKind> force = std::nullopt) const;
    bool learning_ = false;
    PlannerKind planner_ = PlannerKind::Optimized;
    const ValidationMode validation_;
    std::filesystem::path directory_;
    std::unordered_map<ObjectId, Entry> entries_;
};
}
