#pragma once

#include "reclaim/planner.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace reclaim {

using Bytes = std::vector<std::byte>;
using ByteView = std::span<const std::byte>;
using Recipe = std::function<void(std::span<const ByteView>, std::span<std::byte>)>;

enum class ValidationMode { Strict, TrustedRecipe };
enum class EvictionPolicy { LruPreserve, LruRecompute, CostAware, DependencyAware };
enum class EvictionAction { PreserveBytes, KeepRecipe };

const char* to_string(EvictionPolicy policy) noexcept;
const char* to_string(EvictionAction action) noexcept;

struct StepMeasurement {
    RecoveryStep step;
    double operation_us = 0;
    double validation_us = 0;
};

struct PreservationMeasurement {
    std::size_t bytes = 0;
    double open_us = 0;
    double write_us = 0;
    double close_us = 0;
    double rename_us = 0;
    double other_us = 0;
    double total_us = 0;
};

struct EvictionEvent {
    ObjectId object;
    EvictionAction action = EvictionAction::PreserveBytes;
    std::size_t bytes_freed = 0;
    double estimated_recovery_us = 0;
    double estimated_write_us = 0;
    bool write_cost_known = false;
    double measured_write_us = 0;
    double score = 0;
    std::size_t transitive_dependents = 0;
    double dependent_weight = 0;
    double dependency_penalty_us = 0;
    PreservationMeasurement preservation;
    double discard_us = 0;
};

struct EvictionReport {
    std::size_t budget_bytes = 0;
    std::size_t resident_before_bytes = 0;
    std::size_t resident_after_bytes = 0;
    std::size_t bytes_freed = 0;
    double selection_us = 0;
    double preservation_us = 0;
    double preservation_open_us = 0;
    double preservation_write_us = 0;
    double preservation_close_us = 0;
    double preservation_rename_us = 0;
    double preservation_other_us = 0;
    double discard_us = 0;
    double bookkeeping_us = 0;
    std::size_t candidates_considered = 0;
    std::size_t candidates_with_dependents = 0;
    std::size_t max_transitive_dependents_seen = 0;
    double max_dependent_weight_seen = 0;
    double max_dependency_penalty_us_seen = 0;
    ObjectId max_dependency_penalty_object;
    double total_us = 0;
    std::vector<EvictionEvent> events;
};

struct RecoveryReport {
    RecoveryPlan plan;
    std::vector<StepMeasurement> measurements;
    double planning_us = 0;
    double snapshot_us = 0;
    double search_us = 0; // excludes registry validation
    PlannerStats planner_stats;
    EvictionReport post_recovery_evictions;
    double total_us = 0;
};

// Single-threaded research runtime. ByteViews are borrowed and may be invalidated
// by any operation that can evict or materialize objects. Recipes must be
// deterministic, side-effect-free, and use only declared dependencies plus
// immutable scalar captures. They must not retain borrowed views.
//
// The optional memory budget limits registered resident payload bytes only. It
// is not an OS-enforced RSS limit: metadata, recipes, temporary buffers, caller
// allocations, allocator overhead, and the filesystem page cache are excluded.
class Runtime {
public:
    explicit Runtime(std::filesystem::path backing_root = std::filesystem::temp_directory_path(),
                     ValidationMode validation = ValidationMode::Strict);
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    // Dependencies must already exist. Recipe dependencies must also be resident
    // at registration so the runtime can verify the recipe against the original
    // bytes before ever allowing recipe-only eviction. Costs are supplied
    // estimates, not timings. If a budget is active, admission may evict objects.
    void add(Object metadata, Bytes bytes, Recipe recipe = {});
    double preserve(const ObjectId& id); // actual file-write duration (not durable fsync)
    void discard(const ObjectId& id);
    RecoveryReport materialize(const ObjectId& id,
                               std::optional<RecoveryKind> force_target = std::nullopt);

    // A budget constrains only payloads currently owned by this runtime. Setting
    // a lower budget immediately attempts to reclaim enough resident payload.
    EvictionReport set_memory_budget(std::size_t bytes);
    void clear_memory_budget() noexcept { memory_budget_.reset(); }
    void set_eviction_policy(EvictionPolicy policy) noexcept { eviction_policy_ = policy; }
    EvictionPolicy eviction_policy() const noexcept { return eviction_policy_; }
    // Heuristic coefficient for the dependency-aware eviction penalty. Exposed
    // so Stage 2.1 can measure policy sensitivity rather than burying 0.25.
    void set_dependency_penalty_weight(double weight);
    double dependency_penalty_weight() const noexcept { return dependency_penalty_weight_; }
    std::optional<std::size_t> memory_budget() const noexcept { return memory_budget_; }
    EvictionReport enforce_budget();
    const EvictionReport& last_eviction_report() const noexcept { return last_eviction_report_; }

    // Learning is opt-in. First observation replaces the initial estimate;
    // subsequent observations use an EWMA of operation + validation latency.
    void set_planner(PlannerKind kind) noexcept { planner_ = kind; }
    void set_learning(bool enabled) noexcept { learning_ = enabled; }
    // Outside the timed recovery: warm the file or request cache eviction.
    // Cold is advisory, not a guarantee of a physical storage read.
    void prepare_local_read(const ObjectId& id, bool cold);

    // Access updates the object's recency/frequency metadata.
    ByteView view(const ObjectId& id);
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
        std::size_t compute_samples = 0;
        std::size_t read_samples = 0;
        std::size_t write_samples = 0;
        bool recipe_verified = false;
        std::uint64_t last_access = 0;
        std::uint64_t access_count = 0;
    };

    struct SelectionDiagnostics {
        std::size_t candidates_considered = 0;
        std::size_t candidates_with_dependents = 0;
        std::size_t max_transitive_dependents = 0;
        double max_dependent_weight = 0;
        double max_dependency_penalty_us = 0;
        ObjectId max_dependency_penalty_object;
    };

    struct Candidate {
        ObjectId id;
        EvictionAction action = EvictionAction::PreserveBytes;
        double estimated_recovery_us = 0;
        double estimated_write_us = 0;
        bool write_cost_known = false;
        double score = 0;
        std::size_t transitive_dependents = 0;
        double dependent_weight = 0;
        double dependency_penalty_us = 0;
        std::uint64_t last_access = 0;
    };

    static std::uint64_t fingerprint(ByteView data);
    static double access_weight(const Entry& entry, std::uint64_t now) noexcept;
    void touch(const ObjectId& id);
    SemanticRegistry snapshot_without(const ObjectId* missing, const ObjectId* target = nullptr,
                                      std::optional<RecoveryKind> force = std::nullopt) const;
    SemanticRegistry snapshot_for_eviction(const ObjectId& candidate, RecoveryKind forced) const;
    std::optional<RecoveryPlan> estimate_eviction_route(const ObjectId& id, RecoveryKind forced) const;
    std::optional<Candidate> choose_victim(const std::unordered_set<ObjectId>& protected_ids,
                                           SelectionDiagnostics* diagnostics = nullptr);
    std::size_t count_transitive_dependents(const ObjectId& id,
                                            const std::unordered_map<ObjectId, std::vector<ObjectId>>& reverse) const;
    EvictionReport reclaim_to_fit(std::size_t incoming_bytes,
                                  const std::unordered_set<ObjectId>& protected_ids = {});
    void ensure_capacity(std::size_t incoming_bytes);
    void drop_saved_copy(const ObjectId& id);
    PreservationMeasurement preserve_measured(const ObjectId& id);

    bool learning_ = false;
    PlannerKind planner_ = PlannerKind::Optimized;
    EvictionPolicy eviction_policy_ = EvictionPolicy::LruPreserve;
    double dependency_penalty_weight_ = 0.25;
    const ValidationMode validation_;
    std::filesystem::path directory_;
    std::unordered_map<ObjectId, Entry> entries_;
    std::optional<std::size_t> memory_budget_;
    std::uint64_t access_clock_ = 0;
    EvictionReport last_eviction_report_;
};

}
