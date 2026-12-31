#include "reclaim/runtime.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <fcntl.h>
#include <limits>
#include <queue>
#include <sys/types.h>
#include <stdexcept>
#include <system_error>
#include <unordered_set>
#include <unistd.h>
#include <utility>

namespace reclaim {
namespace {
using Clock = std::chrono::steady_clock;

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

std::filesystem::path private_directory(const std::filesystem::path& root) {
    auto pattern = (root / "reclaim-stage1-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
        throw std::runtime_error("Cannot create local backing directory");
    return pattern;
}

std::streamsize stream_size(std::size_t n) {
    if (n > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()))
        throw std::length_error("Object too large for file I/O");
    return static_cast<std::streamsize>(n);
}

void write_all(int fd, ByteView bytes, const ObjectId& id) {
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto remaining = bytes.size() - offset;
        const auto amount = ::write(fd, bytes.data() + offset, remaining);
        if (amount < 0) {
            if (errno == EINTR) continue;
            throw std::system_error(errno, std::generic_category(), "write backing object " + id);
        }
        if (amount == 0) throw std::runtime_error("Zero-length backing write: " + id);
        offset += static_cast<std::size_t>(amount);
    }
}

bool valid_cost(const std::optional<double>& cost) {
    return !cost || (std::isfinite(*cost) && *cost >= 0.0);
}

} // namespace

const char* to_string(EvictionPolicy policy) noexcept {
    switch (policy) {
        case EvictionPolicy::LruPreserve: return "lru-preserve";
        case EvictionPolicy::LruRecompute: return "lru-recompute";
        case EvictionPolicy::CostAware: return "cost-aware";
        case EvictionPolicy::DependencyAware: return "dependency-aware";
    }
    return "unknown";
}

const char* to_string(EvictionAction action) noexcept {
    switch (action) {
        case EvictionAction::PreserveBytes: return "preserve-bytes";
        case EvictionAction::KeepRecipe: return "keep-recipe";
    }
    return "unknown";
}

Runtime::Runtime(std::filesystem::path root, ValidationMode validation)
    : validation_(validation), directory_(private_directory(root)) {}

Runtime::~Runtime() {
    std::error_code ec;
    std::filesystem::remove_all(directory_, ec);
}

std::uint64_t Runtime::fingerprint(ByteView data) {
    // FNV-1a: accidental corruption check only, not a proof of equality.
    std::uint64_t h = 14695981039346656037ULL;
    for (auto b : data) {
        h ^= std::to_integer<unsigned char>(b);
        h *= 1099511628211ULL;
    }
    return h;
}

double Runtime::access_weight(const Entry& entry, std::uint64_t now) noexcept {
    const auto age = now >= entry.last_access ? now - entry.last_access : 0;
    const double frequency = std::log1p(static_cast<double>(entry.access_count));
    // A deliberately simple recency/frequency heuristic, not a probability.
    return 1.0 + frequency / (1.0 + static_cast<double>(age));
}

void Runtime::touch(const ObjectId& id) {
    auto& entry = entries_.at(id);
    ++access_clock_;
    entry.last_access = access_clock_;
    ++entry.access_count;
}

void Runtime::set_dependency_penalty_weight(double weight) {
    if (!std::isfinite(weight) || weight < 0.0)
        throw std::invalid_argument("Dependency penalty weight must be finite and non-negative");
    dependency_penalty_weight_ = weight;
}

void Runtime::add(Object metadata, Bytes bytes, Recipe recipe) {
    if (metadata.id.empty() || metadata.size_bytes == 0 || metadata.size_bytes != bytes.size())
        throw std::invalid_argument("Invalid object ID or size");
    if (entries_.contains(metadata.id))
        throw std::invalid_argument("Duplicate object: " + metadata.id);
    if (metadata.decompress_us || metadata.remote_server_us)
        throw std::invalid_argument("Stage 2 executor supports local read and recomputation only");
    if (static_cast<bool>(recipe) != metadata.compute_us.has_value())
        throw std::invalid_argument("Recipe and compute estimate must both be provided");
    if (!valid_cost(metadata.compute_us) || !valid_cost(metadata.local_read_us) ||
        !valid_cost(metadata.local_write_us))
        throw std::invalid_argument("Invalid recovery or preservation cost estimate");
    std::vector<ByteView> recipe_inputs;
    recipe_inputs.reserve(metadata.dependencies.size());
    for (const auto& dep : metadata.dependencies) {
        const auto found = entries_.find(dep);
        if (found == entries_.end())
            throw std::invalid_argument("Unregistered dependency: " + dep);
        if (recipe) {
            if (!found->second.bytes)
                throw std::invalid_argument("Recipe dependency must be resident during registration: " + dep);
            recipe_inputs.emplace_back(*found->second.bytes);
        }
    }

    const auto hash = fingerprint(bytes);
    if (recipe) {
        // Qualify the recipe while the original output and all dependency
        // versions are still available. A fingerprint at recovery time can
        // detect a bad recipe, but cannot restore data already discarded.
        Bytes verification(bytes.size());
        recipe(recipe_inputs, verification);
        if (!std::ranges::equal(verification, bytes))
            throw std::invalid_argument("Reconstruction recipe does not reproduce registered object: " + metadata.id);
    }

    // The budget covers registered resident payloads. The caller's incoming
    // vector is already allocated and is transferred into the runtime below.
    ensure_capacity(bytes.size());

    const auto id = metadata.id;
    const auto file = directory_ / (std::to_string(entries_.size()) + ".bin");
    metadata.resident = true;

    Entry entry;
    entry.metadata = std::move(metadata);
    entry.bytes.emplace(std::move(bytes));
    entry.recipe = std::move(recipe);
    entry.file = file;
    entry.fingerprint = hash;
    entry.recipe_verified = static_cast<bool>(entry.recipe);
    ++access_clock_;
    entry.last_access = access_clock_;
    entry.access_count = 1;
    entries_.emplace(id, std::move(entry));

    if (memory_budget_) last_eviction_report_.resident_after_bytes = resident_bytes();
}

ByteView Runtime::view(const ObjectId& id) {
    auto& entry = entries_.at(id);
    if (!entry.bytes) throw std::runtime_error("Object not resident: " + id);
    touch(id);
    return *entry.bytes;
}

bool Runtime::resident(const ObjectId& id) const {
    return entries_.at(id).bytes.has_value();
}

std::size_t Runtime::resident_bytes() const {
    std::size_t total = 0;
    for (const auto& [id, entry] : entries_) {
        (void)id;
        if (entry.bytes) {
            if (entry.bytes->size() > std::numeric_limits<std::size_t>::max() - total)
                throw std::overflow_error("Resident-byte accounting overflow");
            total += entry.bytes->size();
        }
    }
    return total;
}

SemanticRegistry Runtime::snapshot_without(const ObjectId* missing, const ObjectId* target,
                                            std::optional<RecoveryKind> force) const {
    SemanticRegistry registry;
    for (const auto& [id, entry] : entries_) {
        auto object = entry.metadata;
        object.resident = entry.bytes.has_value() && (!missing || *missing != id);
        if (entry.recipe && !entry.recipe_verified) object.compute_us.reset();
        if (!entry.saved || !std::filesystem::is_regular_file(entry.file))
            object.local_read_us.reset();
        if (target && id == *target && !object.resident && force) {
            if (*force == RecoveryKind::Recompute) object.local_read_us.reset();
            else if (*force == RecoveryKind::LocalRead) object.compute_us.reset();
        }
        registry.add(std::move(object));
    }
    return registry;
}

SemanticRegistry Runtime::snapshot_for_eviction(const ObjectId& candidate,
                                                 RecoveryKind forced) const {
    SemanticRegistry registry;
    for (const auto& [id, entry] : entries_) {
        auto object = entry.metadata;
        object.resident = entry.bytes.has_value() && id != candidate;
        if (entry.recipe && !entry.recipe_verified) object.compute_us.reset();

        const bool has_saved_copy = entry.saved && std::filesystem::is_regular_file(entry.file);
        if (!has_saved_copy && id != candidate) object.local_read_us.reset();

        if (id == candidate) {
            // For a LocalRead estimate, retain the supplied read estimate even
            // if the bytes have not yet been written: this is a hypothetical
            // post-preservation plan. For Recompute, exclude that alternative.
            if (forced == RecoveryKind::Recompute) object.local_read_us.reset();
            if (forced == RecoveryKind::LocalRead) object.compute_us.reset();
        }
        registry.add(std::move(object));
    }
    return registry;
}

std::optional<RecoveryPlan> Runtime::estimate_eviction_route(const ObjectId& id,
                                                              RecoveryKind forced) const {
    try {
        auto registry = snapshot_for_eviction(id, forced);
        auto plan = OptimizedPlanner(registry).plan(id, {});
        if (plan.steps.empty() || plan.steps.back().object != id || plan.steps.back().kind != forced)
            return std::nullopt;
        return plan;
    } catch (const std::runtime_error&) {
        return std::nullopt;
    }
}

std::size_t Runtime::count_transitive_dependents(
    const ObjectId& id,
    const std::unordered_map<ObjectId, std::vector<ObjectId>>& reverse) const {
    std::unordered_set<ObjectId> seen;
    std::queue<ObjectId> pending;
    pending.push(id);
    while (!pending.empty()) {
        auto current = std::move(pending.front());
        pending.pop();
        const auto found = reverse.find(current);
        if (found == reverse.end()) continue;
        for (const auto& dependent : found->second) {
            if (seen.insert(dependent).second) pending.push(dependent);
        }
    }
    seen.erase(id);
    return seen.size();
}

std::optional<Runtime::Candidate> Runtime::choose_victim(
    const std::unordered_set<ObjectId>& protected_ids, SelectionDiagnostics* diagnostics) {
    SelectionDiagnostics local_diagnostics;
    std::unordered_map<ObjectId, std::vector<ObjectId>> reverse;
    reverse.reserve(entries_.size());
    for (const auto& [id, entry] : entries_) {
        for (const auto& dependency : entry.metadata.dependencies)
            reverse[dependency].push_back(id);
    }

    std::optional<Candidate> best;
    const auto now = access_clock_;

    for (const auto& [id, entry] : entries_) {
        if (!entry.bytes || protected_ids.contains(id)) continue;
        ++local_diagnostics.candidates_considered;

        const auto compute_plan = entry.recipe && entry.recipe_verified
            ? estimate_eviction_route(id, RecoveryKind::Recompute)
            : std::optional<RecoveryPlan>{};
        const bool saved_copy = entry.saved && std::filesystem::is_regular_file(entry.file);
        const auto local_plan = (entry.metadata.local_read_us || saved_copy)
            ? estimate_eviction_route(id, RecoveryKind::LocalRead)
            : std::optional<RecoveryPlan>{};

        Candidate candidate;
        candidate.id = id;
        candidate.last_access = entry.last_access;
        candidate.transitive_dependents = count_transitive_dependents(id, reverse);
        local_diagnostics.max_transitive_dependents = std::max(
            local_diagnostics.max_transitive_dependents, candidate.transitive_dependents);
        if (candidate.transitive_dependents > 0)
            ++local_diagnostics.candidates_with_dependents;

        const double write_estimate = saved_copy ? 0.0 : entry.metadata.local_write_us.value_or(0.0);
        const bool write_cost_known = saved_copy || entry.metadata.local_write_us.has_value();
        candidate.write_cost_known = write_cost_known;

        switch (eviction_policy_) {
            case EvictionPolicy::LruPreserve:
                if (!local_plan) continue;
                candidate.action = EvictionAction::PreserveBytes;
                candidate.estimated_recovery_us = local_plan->estimated_total_us;
                candidate.estimated_write_us = write_estimate;
                break;

            case EvictionPolicy::LruRecompute:
                if (compute_plan) {
                    candidate.action = EvictionAction::KeepRecipe;
                    candidate.estimated_recovery_us = compute_plan->estimated_total_us;
                } else if (local_plan) {
                    candidate.action = EvictionAction::PreserveBytes;
                    candidate.estimated_recovery_us = local_plan->estimated_total_us;
                    candidate.estimated_write_us = write_estimate;
                } else {
                    continue;
                }
                break;

            case EvictionPolicy::CostAware:
            case EvictionPolicy::DependencyAware: {
                const double compute_cost = compute_plan
                    ? compute_plan->estimated_total_us
                    : std::numeric_limits<double>::infinity();
                double read_cost = std::numeric_limits<double>::infinity();
                if (local_plan && write_cost_known)
                    read_cost = local_plan->estimated_total_us + write_estimate;
                else if (local_plan && !compute_plan)
                    // If retrieval is the only valid route, preserve it even
                    // without a write-cost estimate; report the estimate as unknown/zero.
                    read_cost = local_plan->estimated_total_us;

                if (!compute_plan && !local_plan) continue;
                if (read_cost < compute_cost) {
                    candidate.action = EvictionAction::PreserveBytes;
                    candidate.estimated_recovery_us = local_plan->estimated_total_us;
                    candidate.estimated_write_us = write_estimate;
                } else if (compute_plan) {
                    candidate.action = EvictionAction::KeepRecipe;
                    candidate.estimated_recovery_us = compute_plan->estimated_total_us;
                } else {
                    candidate.action = EvictionAction::PreserveBytes;
                    candidate.estimated_recovery_us = local_plan->estimated_total_us;
                    candidate.estimated_write_us = write_estimate;
                }
                break;
            }
        }

        const double reuse = access_weight(entry, now);
        double projected_cost = candidate.estimated_recovery_us * reuse + candidate.estimated_write_us;
        if (eviction_policy_ == EvictionPolicy::DependencyAware) {
            // Experimental proxy for the future value of retaining a shared
            // dependency. It is intentionally observable in the event log so
            // workloads can test whether this heuristic predicts real savings.
            double descendant_weight = 0.0;
            std::queue<ObjectId> pending;
            std::unordered_set<ObjectId> seen;
            pending.push(id);
            while (!pending.empty()) {
                auto current = std::move(pending.front());
                pending.pop();
                const auto found = reverse.find(current);
                if (found == reverse.end()) continue;
                for (const auto& dependent : found->second) {
                    if (!seen.insert(dependent).second) continue;
                    const auto dependent_entry = entries_.find(dependent);
                    if (dependent_entry != entries_.end()) {
                        descendant_weight += access_weight(dependent_entry->second, now);
                        pending.push(dependent);
                    }
                }
            }
            candidate.dependent_weight = descendant_weight;
            candidate.dependency_penalty_us = candidate.estimated_recovery_us *
                dependency_penalty_weight_ * descendant_weight;
            projected_cost += candidate.dependency_penalty_us;
            local_diagnostics.max_dependent_weight = std::max(
                local_diagnostics.max_dependent_weight, descendant_weight);
            if (candidate.dependency_penalty_us > local_diagnostics.max_dependency_penalty_us) {
                local_diagnostics.max_dependency_penalty_us = candidate.dependency_penalty_us;
                local_diagnostics.max_dependency_penalty_object = id;
            }
        }

        candidate.score = projected_cost / static_cast<double>(entry.metadata.size_bytes);
        if (!std::isfinite(candidate.score)) continue;

        const bool better = !best ||
            ((eviction_policy_ == EvictionPolicy::LruPreserve ||
              eviction_policy_ == EvictionPolicy::LruRecompute)
                ? (candidate.last_access < best->last_access ||
                   (candidate.last_access == best->last_access && candidate.id < best->id))
                : (candidate.score < best->score ||
                   (candidate.score == best->score && candidate.id < best->id)));
        if (better) best = std::move(candidate);
    }
    if (diagnostics) *diagnostics = std::move(local_diagnostics);
    return best;
}

EvictionReport Runtime::reclaim_to_fit(
    std::size_t incoming_bytes, const std::unordered_set<ObjectId>& protected_ids) {
    if (!memory_budget_) return {};
    if (incoming_bytes > *memory_budget_)
        throw std::length_error("Incoming object exceeds the managed resident-memory budget");

    const auto start = Clock::now();
    EvictionReport report;
    report.budget_bytes = *memory_budget_;
    report.resident_before_bytes = resident_bytes();

    while (resident_bytes() > *memory_budget_ - incoming_bytes) {
        const auto selection_start = Clock::now();
        SelectionDiagnostics diagnostics;
        auto victim = choose_victim(protected_ids, &diagnostics);
        report.selection_us += elapsed(selection_start);
        report.candidates_considered += diagnostics.candidates_considered;
        report.candidates_with_dependents += diagnostics.candidates_with_dependents;
        report.max_transitive_dependents_seen = std::max(
            report.max_transitive_dependents_seen, diagnostics.max_transitive_dependents);
        report.max_dependent_weight_seen = std::max(
            report.max_dependent_weight_seen, diagnostics.max_dependent_weight);
        if (diagnostics.max_dependency_penalty_us > report.max_dependency_penalty_us_seen) {
            report.max_dependency_penalty_us_seen = diagnostics.max_dependency_penalty_us;
            report.max_dependency_penalty_object = diagnostics.max_dependency_penalty_object;
        }
        if (!victim) {
            report.resident_after_bytes = resident_bytes();
            report.total_us = elapsed(start);
            report.bookkeeping_us = std::max(0.0, report.total_us - report.selection_us -
                report.preservation_us - report.discard_us);
            last_eviction_report_ = report;
            throw std::runtime_error("Memory budget cannot be met: no safely evictable resident object");
        }

        auto& entry = entries_.at(victim->id);
        const auto before = resident_bytes();
        PreservationMeasurement preservation;
        if (victim->action == EvictionAction::PreserveBytes &&
            !(entry.saved && std::filesystem::is_regular_file(entry.file))) {
            preservation = preserve_measured(victim->id);
            report.preservation_us += preservation.total_us;
            report.preservation_open_us += preservation.open_us;
            report.preservation_write_us += preservation.write_us;
            report.preservation_close_us += preservation.close_us;
            report.preservation_rename_us += preservation.rename_us;
            report.preservation_other_us += preservation.other_us;
        } else if (victim->action == EvictionAction::KeepRecipe) {
            // A recipe-only decision must not silently retain an older backing
            // copy; otherwise the selected representation is not actually used.
            drop_saved_copy(victim->id);
        }

        const auto discard_start = Clock::now();
        discard(victim->id);
        const double discard_us = elapsed(discard_start);
        report.discard_us += discard_us;
        const auto after = resident_bytes();
        const auto freed = before - after;
        report.bytes_freed += freed;

        EvictionEvent event;
        event.object = victim->id;
        event.action = victim->action;
        event.bytes_freed = freed;
        event.estimated_recovery_us = victim->estimated_recovery_us;
        event.estimated_write_us = victim->estimated_write_us;
        event.write_cost_known = victim->write_cost_known;
        event.measured_write_us = preservation.total_us;
        event.score = victim->score;
        event.transitive_dependents = victim->transitive_dependents;
        event.dependent_weight = victim->dependent_weight;
        event.dependency_penalty_us = victim->dependency_penalty_us;
        event.preservation = preservation;
        event.discard_us = discard_us;
        report.events.push_back(std::move(event));
    }

    report.resident_after_bytes = resident_bytes();
    report.total_us = elapsed(start);
    report.bookkeeping_us = std::max(0.0, report.total_us - report.selection_us -
        report.preservation_us - report.discard_us);
    last_eviction_report_ = report;
    return report;
}

void Runtime::drop_saved_copy(const ObjectId& id) {
    auto& entry = entries_.at(id);
    if (!entry.saved) return;
    std::error_code error;
    const bool removed = std::filesystem::remove(entry.file, error);
    if (error) throw std::filesystem::filesystem_error("Cannot remove saved object copy", entry.file, error);
    if (!removed && std::filesystem::exists(entry.file))
        throw std::runtime_error("Saved object copy could not be removed: " + id);
    entry.saved = false;
}

void Runtime::ensure_capacity(std::size_t incoming_bytes) {
    if (!memory_budget_) return;
    (void)reclaim_to_fit(incoming_bytes);
}

EvictionReport Runtime::set_memory_budget(std::size_t bytes) {
    const auto previous_budget = memory_budget_;
    memory_budget_ = bytes;
    try {
        return reclaim_to_fit(0);
    } catch (...) {
        // A failed limit change must not leave the runtime advertising a budget
        // that it could not satisfy. Earlier safe evictions are not rolled back,
        // but the previous limit (if any) remains authoritative.
        memory_budget_ = previous_budget;
        throw;
    }
}

EvictionReport Runtime::enforce_budget() {
    return reclaim_to_fit(0);
}

SemanticRegistry Runtime::snapshot() const {
    return snapshot_without(nullptr);
}

double Runtime::preserve(const ObjectId& id) {
    return preserve_measured(id).total_us;
}

PreservationMeasurement Runtime::preserve_measured(const ObjectId& id) {
    auto& entry = entries_.at(id);
    if (!entry.metadata.local_read_us)
        throw std::runtime_error("No local read estimate registered: " + id);
    const auto bytes = view(id);
    PreservationMeasurement result;
    result.bytes = bytes.size();
    const auto total_start = Clock::now();
    auto temporary = entry.file;
    temporary += ".tmp";

    int fd = -1;
    try {
        const auto open_start = Clock::now();
        fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        result.open_us = elapsed(open_start);
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), "open temporary backing file " + id);

        const auto write_start = Clock::now();
        write_all(fd, bytes, id);
        result.write_us = elapsed(write_start);

        const auto close_start = Clock::now();
        const int close_result = ::close(fd);
        const int close_error = errno;
        fd = -1;
        result.close_us = elapsed(close_start);
        if (close_result != 0)
            throw std::system_error(close_error, std::generic_category(), "close backing file " + id);

        const auto rename_start = Clock::now();
        if (::rename(temporary.c_str(), entry.file.c_str()) != 0)
            throw std::system_error(errno, std::generic_category(), "commit backing file " + id);
        result.rename_us = elapsed(rename_start);
        entry.saved = true;
    } catch (...) {
        if (fd >= 0) ::close(fd);
        std::error_code ec;
        std::filesystem::remove(temporary, ec);
        throw;
    }
    result.total_us = elapsed(total_start);
    result.other_us = std::max(0.0, result.total_us - result.open_us - result.write_us -
        result.close_us - result.rename_us);
    if (learning_) {
        entry.metadata.local_write_us = entry.write_samples++ == 0
            ? result.total_us
            : 0.8 * *entry.metadata.local_write_us + 0.2 * result.total_us;
    }
    return result;
}

void Runtime::discard(const ObjectId& id) {
    auto& entry = entries_.at(id);
    if (!entry.bytes) return;
    auto registry = snapshot_without(&id);
    // Check all objects, not only the target: a resident dependent might later
    // need a recoverable input. Feasibility, not optimization: all missing
    // objects must retain a valid route. Memoize the boolean result across the DAG.
    registry.validate();
    std::unordered_map<ObjectId, bool> feasible;
    std::function<bool(const ObjectId&)> can_recover = [&](const ObjectId& key) {
        if (const auto it = feasible.find(key); it != feasible.end()) return it->second;
        const auto& object = registry.at(key);
        bool ok = object.resident || object.local_read_us.has_value();
        if (!ok && object.compute_us) {
            ok = std::all_of(object.dependencies.begin(), object.dependencies.end(), can_recover);
        }
        feasible.emplace(key, ok);
        return ok;
    };
    bool overflow_risk = false;
    const double bound = std::numeric_limits<double>::max() /
        (2.0 * static_cast<double>(registry.objects().size()));
    for (const auto& [key, object] : registry.objects()) {
        if (!object.resident && !can_recover(key))
            throw std::runtime_error("No valid recovery route for: " + key);
        if ((object.compute_us && *object.compute_us > bound) ||
            (object.local_read_us && *object.local_read_us > bound))
            overflow_risk = true;
    }
    if (overflow_risk) {
        for (const auto& [key, object] : registry.objects()) {
            (void)object;
            if (!registry.at(key).resident) (void)OptimizedPlanner(registry).plan(key, {});
        }
    }
    entry.bytes.reset();
}

void Runtime::prepare_local_read(const ObjectId& id, bool cold) {
    const auto& entry = entries_.at(id);
    if (!entry.saved) throw std::runtime_error("No saved file: " + id);
    const int fd = ::open(entry.file.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "open backing file");
    struct Guard {
        int fd;
        ~Guard() { ::close(fd); }
    } guard{fd};
    if (cold) {
        if (::fdatasync(fd) != 0)
            throw std::system_error(errno, std::generic_category(), "fdatasync");
        const int error = ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        if (error) throw std::system_error(error, std::generic_category(), "posix_fadvise");
    } else {
        std::array<char, 65536> buffer{};
        for (;;) {
            const auto n = ::read(fd, buffer.data(), buffer.size());
            if (n == 0) break;
            if (n < 0 && errno != EINTR)
                throw std::system_error(errno, std::generic_category(), "warm backing file");
        }
    }
}

RecoveryReport Runtime::materialize(const ObjectId& id,
                                    std::optional<RecoveryKind> force_target) {
    const auto begin = Clock::now();
    if (force_target && *force_target != RecoveryKind::Recompute &&
        *force_target != RecoveryKind::LocalRead)
        throw std::invalid_argument("Unsupported forced recovery route");
    touch(id);
    if (memory_budget_ && entries_.at(id).metadata.size_bytes > *memory_budget_)
        throw std::length_error("Requested object is larger than the managed resident-memory budget");
    auto registry = snapshot_without(nullptr, &id, force_target);
    RecoveryReport result;
    result.snapshot_us = elapsed(begin);

    const auto planning = Clock::now();
    if (planner_ == PlannerKind::Baseline)
        result.plan = RecoveryPlanner(registry).plan(id, {}, &result.planner_stats);
    else
        result.plan = OptimizedPlanner(registry).plan(id, {}, &result.planner_stats);
    result.search_us = std::max(0.0, elapsed(planning) - result.planner_stats.registry_validation_us);
    result.planning_us = elapsed(begin);

    try {
        for (const auto& step : result.plan.steps) {
            auto& entry = entries_.at(step.object);
            if (entry.bytes) continue;
            const auto operation_start = Clock::now();
            Bytes bytes(static_cast<std::size_t>(entry.metadata.size_bytes));
            if (step.kind == RecoveryKind::Recompute) {
                std::vector<ByteView> inputs;
                inputs.reserve(entry.metadata.dependencies.size());
                for (const auto& dependency : entry.metadata.dependencies)
                    inputs.push_back(view(dependency));
                entry.recipe(inputs, bytes);
            } else if (step.kind == RecoveryKind::LocalRead) {
                std::ifstream in(entry.file, std::ios::binary);
                in.read(reinterpret_cast<char*>(bytes.data()), stream_size(bytes.size()));
                if (!in || in.peek() != std::char_traits<char>::eof() || in.bad())
                    throw std::runtime_error("Backing read failed or size mismatch: " + step.object);
            } else {
                throw std::logic_error("Unsupported recovery kind");
            }
            const double operation_us = elapsed(operation_start);
            const auto validation_start = Clock::now();
            double validation_us = 0.0;
            if (validation_ == ValidationMode::Strict || step.kind != RecoveryKind::Recompute) {
                if (fingerprint(bytes) != entry.fingerprint)
                    throw std::runtime_error("Recovery content mismatch: " + step.object);
                validation_us = elapsed(validation_start);
            }
            entry.bytes.emplace(std::move(bytes));
            touch(step.object);
            result.measurements.push_back({step, operation_us, validation_us});
            if (learning_) {
                auto& estimate = step.kind == RecoveryKind::Recompute
                    ? entry.metadata.compute_us : entry.metadata.local_read_us;
                auto& count = step.kind == RecoveryKind::Recompute
                    ? entry.compute_samples : entry.read_samples;
                const double observed = operation_us + validation_us;
                estimate = count++ == 0 ? observed : 0.8 * *estimate + 0.2 * observed;
            }
        }
    } catch (...) {
        // A failed multi-step recovery may have materialized dependencies
        // before a later step failed. Try to return the managed pool to its
        // budget while preserving the requested target and the original error.
        if (memory_budget_) {
            try {
                const std::unordered_set<ObjectId> protected_ids{id};
                (void)reclaim_to_fit(0, protected_ids);
            } catch (...) {
                // Keep the original recovery exception. Any remaining resident
                // dependencies are valid; the failed operation is still reported.
            }
        }
        throw;
    }
    if (memory_budget_) {
        const std::unordered_set<ObjectId> protected_ids{id};
        result.post_recovery_evictions = reclaim_to_fit(0, protected_ids);
    }
    result.total_us = elapsed(begin);
    return result;
}

} // namespace reclaim
