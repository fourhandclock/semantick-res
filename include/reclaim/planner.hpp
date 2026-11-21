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

class RecoveryPlanner {
public:
    explicit RecoveryPlanner(const SemanticRegistry& registry) : registry_(registry) {}
    RecoveryPlan plan(const ObjectId& target, NetworkConditions network) const;

private:
    struct State {
        std::unordered_set<ObjectId> available;
        RecoveryPlan plan;
    };

    void recover(const ObjectId& id, NetworkConditions network, State& state) const;
    const SemanticRegistry& registry_;
};

}