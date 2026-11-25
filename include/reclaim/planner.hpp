#pragma once

#include "reclaim/registry.hpp"

#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

namespace reclaim {

enum class RecoveryKind { Recompute, Decompress, LocalRead, RemoteFetch };

const char* to_string(RecoveryKind kind) noexcept;

struct NetworkConditions {
    double rtt_us = 0.0;
    double bandwidth_bytes_per_us = std::numeric_limits<double>::infinity();
};

struct RecoveryStep {
    ObjectId object;
    RecoveryKind kind;
    double estimated_us = 0.0;
};

struct RecoveryPlan {
    std::vector<RecoveryStep> steps;
    double estimated_total_us = 0.0;
};

enum class PlannerKind { Baseline, Optimized };

struct PlannerStats {
    std::size_t visited = 0; // calls, including resident/available hits
    std::size_t alternatives = 0; // direct options + recipe candidates seen
    std::size_t pruned = 0; // recipe branches cut by a cost bound
    std::size_t state_copies = 0; // full speculative State copies
    std::size_t rolled_back_steps = 0;
    double registry_validation_us = 0;
};

class RecoveryPlanner {
public:
    explicit RecoveryPlanner(const SemanticRegistry& registry) : registry_(registry) {}
    RecoveryPlan plan(const ObjectId& target, NetworkConditions network, PlannerStats* stats = nullptr) const;

private:
    struct State {
        std::unordered_set<ObjectId> available;
        RecoveryPlan plan;
    };

    void recover(const ObjectId& id, NetworkConditions network, State& state, PlannerStats* stats) const;
    const SemanticRegistry& registry_;
};

// Same greedy choices/tie order as RecoveryPlanner; no global optimality claim.
class OptimizedPlanner {
public:
    explicit OptimizedPlanner(const SemanticRegistry& registry) : registry_(registry) {}
    RecoveryPlan plan(const ObjectId& target, NetworkConditions network,
                      PlannerStats* stats = nullptr) const;
private:
    const SemanticRegistry& registry_;
};

}
