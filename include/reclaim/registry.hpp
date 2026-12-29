#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace reclaim {

using ObjectId = std::string;

struct Object {
    ObjectId id;
    std::uint64_t size_bytes = 0;
    std::vector<ObjectId> dependencies;
    bool resident = false;

    std::optional<double> compute_us;
    std::optional<double> decompress_us;
    std::optional<double> local_read_us;
    std::optional<double> local_write_us;
    std::optional<double> remote_server_us;
};

class SemanticRegistry {
public:
    void add(Object object);
    void validate() const;
    const Object& at(const ObjectId& id) const;
    const std::unordered_map<ObjectId, Object>& objects() const noexcept;

private:
    std::unordered_map<ObjectId, Object> objects_;
};

}
