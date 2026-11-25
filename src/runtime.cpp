#include "reclaim/runtime.hpp"

#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <utility>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <system_error>
#include <array>

namespace reclaim {
namespace {
using Clock = std::chrono::steady_clock;
double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}
std::filesystem::path private_directory(const std::filesystem::path& root) {
    auto pattern = (root / "reclaim-stage1-XXXXXX").string();
    if (!::mkdtemp(pattern.data())) throw std::runtime_error("Cannot create local backing directory");
    return pattern;
}
std::streamsize stream_size(std::size_t n) {
    if (n > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()))
        throw std::length_error("Object too large for file I/O");
    return static_cast<std::streamsize>(n);
}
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
    for (auto b : data) { h ^= std::to_integer<unsigned char>(b); h *= 1099511628211ULL; }
    return h;
}
void Runtime::add(Object metadata, Bytes bytes, Recipe recipe) {
    if (metadata.id.empty() || metadata.size_bytes == 0 || metadata.size_bytes != bytes.size())
        throw std::invalid_argument("Invalid object ID or size");
    if (entries_.contains(metadata.id)) throw std::invalid_argument("Duplicate object: " + metadata.id);
    if (metadata.decompress_us || metadata.remote_server_us)
        throw std::invalid_argument("Stage 1 supports local retrieval and recomputation only");
    if (static_cast<bool>(recipe) != metadata.compute_us.has_value())
        throw std::invalid_argument("Recipe and compute estimate must both be provided");
    if (metadata.compute_us && (!std::isfinite(*metadata.compute_us) || *metadata.compute_us < 0))
        throw std::invalid_argument("Invalid compute estimate");
    if (metadata.local_read_us && (!std::isfinite(*metadata.local_read_us) || *metadata.local_read_us < 0))
        throw std::invalid_argument("Invalid local read estimate");
    for (const auto& dep : metadata.dependencies)
        if (!entries_.contains(dep)) throw std::invalid_argument("Unregistered dependency: " + dep);
    const auto id = metadata.id;
    auto file = directory_ / (std::to_string(entries_.size()) + ".bin");
    const auto hash = fingerprint(bytes);
    metadata.resident = true;
    entries_.emplace(id, Entry{std::move(metadata), std::move(bytes), std::move(recipe), std::move(file), false, hash});
}
ByteView Runtime::view(const ObjectId& id) const {
    const auto& e = entries_.at(id);
    if (!e.bytes) throw std::runtime_error("Object not resident: " + id);
    return *e.bytes;
}
bool Runtime::resident(const ObjectId& id) const { return entries_.at(id).bytes.has_value(); }
std::size_t Runtime::resident_bytes() const {
    std::size_t n = 0;
    for (const auto& [id,e] : entries_) { (void)id; if(e.bytes) n += e.bytes->size(); }
    return n;
}
SemanticRegistry Runtime::snapshot_without(const ObjectId* missing, const ObjectId* target,
                                            std::optional<RecoveryKind> force) const {
    SemanticRegistry registry;
    for (const auto& [id,e] : entries_) {
        auto obj = e.metadata;
        obj.resident = e.bytes.has_value() && (!missing || *missing != id);
        if (!e.saved || !std::filesystem::is_regular_file(e.file)) obj.local_read_us.reset();
        if (target && id == *target && !obj.resident && force) {
            if (*force == RecoveryKind::Recompute) obj.local_read_us.reset();
            else obj.compute_us.reset();
        }
        registry.add(std::move(obj));
    }
    return registry;
}
SemanticRegistry Runtime::snapshot() const { return snapshot_without(nullptr); }
double Runtime::preserve(const ObjectId& id) {
    auto& e = entries_.at(id);
    if (!e.metadata.local_read_us) throw std::runtime_error("No local read estimate registered: " + id);
    const auto bytes = view(id);
    const auto start = Clock::now();
    auto temp = e.file; temp += ".tmp";
    try {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), stream_size(bytes.size()));
        out.close();
        if (!out) throw std::runtime_error("Backing write failed: " + id);
        std::filesystem::rename(temp, e.file);
        e.saved = true;
    } catch (...) { std::error_code ec; std::filesystem::remove(temp, ec); throw; }
    return elapsed(start);
}
void Runtime::discard(const ObjectId& id) {
    auto& e = entries_.at(id);
    if (!e.bytes) return;
    auto registry = snapshot_without(&id);
    // Check all objects, not only the target: a resident dependent might later
    // need a recoverable input. All missing objects must retain a valid path.
    // Feasibility, not optimization: all missing objects must have a valid
    // route. Memoize the boolean result across the DAG. The runtime only
    // supports local backing files and recipes, and add() enforces a DAG.
    registry.validate();
    std::unordered_map<ObjectId, bool> feasible;
    std::function<bool(const ObjectId&)> can_recover = [&](const ObjectId& key) {
        if (auto it = feasible.find(key); it != feasible.end()) return it->second;
        const auto& obj = registry.at(key);
        bool ok = obj.resident || obj.local_read_us.has_value();
        if (!ok && obj.compute_us)
            ok = std::all_of(obj.dependencies.begin(), obj.dependencies.end(), can_recover);
        feasible.emplace(key, ok);
        return ok;
    };
    bool overflow_risk = false;
    const double bound = std::numeric_limits<double>::max() /
        (2.0 * static_cast<double>(registry.objects().size()));
    for (const auto& [key,obj] : registry.objects()) {
        if (!obj.resident && !can_recover(key))
            throw std::runtime_error("No valid recovery route for: " + key);
        if ((obj.compute_us && *obj.compute_us > bound) ||
            (obj.local_read_us && *obj.local_read_us > bound)) overflow_risk = true;
    }
    // Preserve the old finite-cost feasibility check for pathological inputs.
    if (overflow_risk) for (const auto& [key,obj] : registry.objects())
        if (!obj.resident) (void)OptimizedPlanner(registry).plan(key, {});
    e.bytes.reset();
}
void Runtime::prepare_local_read(const ObjectId& id, bool cold) {
    const auto& e = entries_.at(id);
    if (!e.saved) throw std::runtime_error("No saved file: " + id);
    const int fd = ::open(e.file.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "open backing file");
    struct Guard { int fd; ~Guard() { ::close(fd); } } guard{fd};
    if (cold) {
        if (::fdatasync(fd) != 0) throw std::system_error(errno, std::generic_category(), "fdatasync");
        const int err = ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        if (err) throw std::system_error(err, std::generic_category(), "posix_fadvise");
    } else {
        std::array<char, 65536> buf;
        for (;;) {
            const auto n = ::read(fd, buf.data(), buf.size());
            if (n == 0) break;
            if (n < 0 && errno != EINTR) throw std::system_error(errno, std::generic_category(), "warm backing file");
        }
    }
}
RecoveryReport Runtime::materialize(const ObjectId& id, std::optional<RecoveryKind> force_target) {
    const auto begin = Clock::now();
    if (force_target && *force_target != RecoveryKind::Recompute && *force_target != RecoveryKind::LocalRead)
        throw std::invalid_argument("Unsupported forced recovery route");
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
    for (const auto& step : result.plan.steps) {
        auto& e = entries_.at(step.object);
        if (e.bytes) continue;
        const auto start = Clock::now();
        Bytes bytes(static_cast<std::size_t>(e.metadata.size_bytes));
        if (step.kind == RecoveryKind::Recompute) {
            std::vector<ByteView> inputs;
            inputs.reserve(e.metadata.dependencies.size());
            for (const auto& dep : e.metadata.dependencies) inputs.push_back(view(dep));
            e.recipe(inputs, bytes);
        } else if (step.kind == RecoveryKind::LocalRead) {
            std::ifstream in(e.file, std::ios::binary);
            in.read(reinterpret_cast<char*>(bytes.data()), stream_size(bytes.size()));
            if (!in || in.peek() != std::char_traits<char>::eof() || in.bad())
                throw std::runtime_error("Backing read failed or size mismatch: " + step.object);
        } else throw std::logic_error("Unsupported recovery kind");
        const auto operation_us = elapsed(start);
        const auto check = Clock::now();
        double validation_us = 0;
        if (validation_ == ValidationMode::Strict || step.kind != RecoveryKind::Recompute) {
            if (fingerprint(bytes) != e.fingerprint)
                throw std::runtime_error("Recovery content mismatch: " + step.object);
            validation_us = elapsed(check);
        }
        e.bytes.emplace(std::move(bytes));
        result.measurements.push_back({step, operation_us, validation_us});
        if (learning_) {
            auto& estimate = step.kind == RecoveryKind::Recompute ? e.metadata.compute_us : e.metadata.local_read_us;
            auto& count = step.kind == RecoveryKind::Recompute ? e.compute_samples : e.read_samples;
            const double observed = operation_us + validation_us;
            estimate = count++ == 0 ? observed : 0.8 * *estimate + 0.2 * observed;
        }
    }
    result.total_us = elapsed(begin);
    return result;
}
}
