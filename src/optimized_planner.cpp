#include "reclaim/planner.hpp"
#include <chrono>
#include <cmath>
#include <optional>
#include <stdexcept>

namespace reclaim {
namespace {
// A plan is an undo log: rollback removes only objects added by this branch.
// Resident objects are never inserted into the log. Costs are accumulated in
// the baseline's order (including floating-point tie behavior).
struct Search {
    const SemanticRegistry& registry;
    NetworkConditions net;
    PlannerStats* stats;
    std::unordered_set<ObjectId> available;
    RecoveryPlan plan;

    void append(const ObjectId& id, RecoveryKind kind, double cost) {
        available.insert(id);
        plan.steps.push_back({id, kind, cost});
        plan.estimated_total_us += cost;
    }
    void rollback(std::size_t mark, double total) {
        if (stats) stats->rolled_back_steps += plan.steps.size() - mark;
        while (plan.steps.size() > mark) {
            available.erase(plan.steps.back().object);
            plan.steps.pop_back();
        }
        plan.estimated_total_us = total;
    }
    bool recover(const ObjectId& id) {
        if (stats) ++stats->visited;
        const auto& obj = registry.at(id);
        if (obj.resident || available.contains(id)) return true;
        const auto mark = plan.steps.size();
        const double base = plan.estimated_total_us;
        double best = std::numeric_limits<double>::infinity();
        std::optional<RecoveryStep> direct;
        auto consider = [&](RecoveryKind kind, double cost) {
            if (stats) ++stats->alternatives;
            const double total = base + cost;
            if (std::isfinite(total) && total < best) {
                best = total;
                direct = RecoveryStep{id, kind, cost};
            }
        };
        if (obj.decompress_us) consider(RecoveryKind::Decompress, *obj.decompress_us);
        if (obj.local_read_us) consider(RecoveryKind::LocalRead, *obj.local_read_us);
        if (obj.remote_server_us) {
            const double cost = *obj.remote_server_us + net.rtt_us +
                static_cast<double>(obj.size_bytes) / net.bandwidth_bytes_per_us;
            if (std::isfinite(cost)) consider(RecoveryKind::RemoteFetch, cost);
        }
        if (obj.compute_us) {
            if (stats) ++stats->alternatives;
            bool feasible = true;
            // Nonnegative additive costs: even with free remaining dependencies,
            // this branch cannot beat an incumbent at or below the lower bound.
            // Direct recovery wins ties, exactly as in the baseline.
            auto cannot_win = [&] {
                return plan.estimated_total_us + *obj.compute_us >= best;
            };
            if (cannot_win()) {
                if (stats) ++stats->pruned;
                feasible = false;
            }
            if (feasible) for (const auto& dep : obj.dependencies) {
                if (!recover(dep)) { feasible = false; break; }
                if (cannot_win()) {
                    if (stats) ++stats->pruned;
                    feasible = false; break;
                }
            }
            if (feasible) {
                append(id, RecoveryKind::Recompute, *obj.compute_us);
                return true;
            }
            rollback(mark, base);
        }
        if (!direct) return false;
        append(id, direct->kind, direct->estimated_us);
        return true;
    }
};
}
RecoveryPlan OptimizedPlanner::plan(const ObjectId& target, NetworkConditions net, PlannerStats* stats) const {
    if (stats) *stats = {};
    const auto start = std::chrono::steady_clock::now();
    registry_.validate();
    if (stats) stats->registry_validation_us = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count();
    if (!std::isfinite(net.rtt_us) || net.rtt_us < 0.0 ||
        !(net.bandwidth_bytes_per_us > 0.0) || std::isnan(net.bandwidth_bytes_per_us))
        throw std::invalid_argument("Invalid network conditions");
    registry_.at(target);
    Search search{registry_, net, stats, {}, {}};
    if (!search.recover(target)) throw std::runtime_error("No valid recovery route for: " + target);
    return std::move(search.plan);
}
}
