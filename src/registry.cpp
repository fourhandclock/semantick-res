#include "reclaim/registry.hpp"

#include <cmath>
#include <functional>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace reclaim {

void SemanticRegistry::add(Object object) {
    if (object.id.empty()) throw std::invalid_argument("Object ID must not be empty");
    if (object.size_bytes == 0) throw std::invalid_argument("Object size must be positive");
    const auto id = object.id;
    const auto [it, inserted] = objects_.emplace(id, std::move(object));
    (void)it;
    if (!inserted) throw std::invalid_argument("Duplicate object: " + id);
}

const Object& SemanticRegistry::at(const ObjectId& id) const {
    const auto it = objects_.find(id);
    if (it == objects_.end()) throw std::out_of_range("Unknown object: " + id);
    return it->second;
}

const std::unordered_map<ObjectId, Object>& SemanticRegistry::objects() const noexcept {
    return objects_;
}

void SemanticRegistry::validate() const {
    enum class Visit { Active, Done };
    std::unordered_map<ObjectId, Visit> visited;
    std::function<void(const ObjectId&)> visit = [&](const ObjectId& id) {
        const auto state = visited.find(id);
        if (state != visited.end()) {
            if (state->second == Visit::Active)
                throw std::invalid_argument("Dependency cycle involving: " + id);
            return;
        }
        visited.emplace(id, Visit::Active);
        const auto& object = at(id);
        auto check_cost = [&](std::optional<double> value, const char* field) {
            if (value && (!std::isfinite(*value) || *value < 0.0))
                throw std::invalid_argument("Invalid " + std::string(field) + " on " + id);
        };
        check_cost(object.compute_us, "compute cost");
        check_cost(object.decompress_us, "decompression cost");
        check_cost(object.local_read_us, "local read cost");
        check_cost(object.local_write_us, "local write cost");
        check_cost(object.remote_server_us, "remote server cost");
        for (const auto& dep : object.dependencies) visit(dep);
        visited[id] = Visit::Done;
    };
    for (const auto& [id, object] : objects_) {
        (void)object;
        visit(id);
    }
}

}
