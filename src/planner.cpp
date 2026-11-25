#include "reclaim/planner.hpp"

#include <cmath>
#include <chrono>
#include <optional>
#include <stdexcept>
#include <utility>

namespace reclaim {

const char* to_string(RecoveryKind kind) noexcept {
    switch (kind) { // there's probably a better way to handle this
        case RecoveryKind::Recompute: return "recompute";
        case RecoveryKind::Decompress: return "decompress";
        case RecoveryKind::LocalRead: return "local read";
        case RecoveryKind::RemoteFetch: return "remote fetch";
    }
    return "unknown";
}

RecoveryPlan RecoveryPlanner::plan(const ObjectId& target, NetworkConditions network, PlannerStats* stats) const {
    if (stats) *stats = {};
    const auto start = std::chrono::steady_clock::now();
    registry_.validate();
    if (stats) stats->registry_validation_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now()-start).count();
    if (!std::isfinite(network.rtt_us) || network.rtt_us < 0.0 ||
        !(network.bandwidth_bytes_per_us > 0.0) ||
        std::isnan(network.bandwidth_bytes_per_us)) {
        throw std::invalid_argument("Invalid network conditions");
    }
    registry_.at(target); // fail explicitly if target does not exist

    State state;
    for (const auto& [id, object] : registry_.objects()) {
        if (object.resident) state.available.insert(id);
    }
    recover(target, network, state, stats);
    return std::move(state.plan);
}

void RecoveryPlanner::recover(const ObjectId& id, NetworkConditions net, State& state, PlannerStats* stats) const {
    if (stats) ++stats->visited;
    if (state.available.contains(id)) return;

    const Object& obj = registry_.at(id);
    const double baseline = state.plan.estimated_total_us;
    std::optional<State> best;

    auto consider = [&](State candidate) {
        if (!best || candidate.plan.estimated_total_us < best->plan.estimated_total_us)
            best = std::move(candidate);
    };
    auto append_direct = [&](RecoveryKind kind, double cost) {
        if (stats) { ++stats->alternatives; ++stats->state_copies; }
        State candidate = state;
        candidate.available.insert(id);
        candidate.plan.steps.push_back({id, kind, cost});
        candidate.plan.estimated_total_us += cost;
        if (std::isfinite(candidate.plan.estimated_total_us)) consider(std::move(candidate));
    };

    if (obj.decompress_us) append_direct(RecoveryKind::Decompress, *obj.decompress_us);
    if (obj.local_read_us) append_direct(RecoveryKind::LocalRead, *obj.local_read_us);
    if (obj.remote_server_us) {
        const double remote_cost = *obj.remote_server_us + net.rtt_us +
            static_cast<double>(obj.size_bytes) / net.bandwidth_bytes_per_us;
        if (std::isfinite(remote_cost)) append_direct(RecoveryKind::RemoteFetch, remote_cost);
    }

    if (obj.compute_us) {
        if (stats) { ++stats->alternatives; ++stats->state_copies; }
        State candidate = state;
        try {
            for (const auto& dep : obj.dependencies) recover(dep, net, candidate, stats);
            candidate.available.insert(id);
            candidate.plan.steps.push_back({id, RecoveryKind::Recompute, *obj.compute_us});
            candidate.plan.estimated_total_us += *obj.compute_us;
            if (std::isfinite(candidate.plan.estimated_total_us)) consider(std::move(candidate));
        } catch (const std::runtime_error&) {
            // If dependencies cannot be recovered, another strategy might work.
        }
    }

    if (!best) throw std::runtime_error("No valid recovery route for: " + id);
    if (best->plan.estimated_total_us < baseline)
        throw std::logic_error("Recovery cost decreased unexpectedly");
    state = std::move(*best);
}

} 
