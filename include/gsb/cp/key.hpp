#pragma once

#include <ostream>
#include <string>
#include <tuple>
#include <utility>

namespace gsb::cp {

// Deterministic object identity. Namespaced objects are addressed as
// "namespace/name"; cluster-scoped objects use the bare name. The canonical
// string form is the stable map key used by every queue/cache structure.
struct ObjectKey {
    std::string ns;
    std::string name;

    ObjectKey() = default;
    ObjectKey(std::string namespace_name, std::string object_name)
        : ns(std::move(namespace_name)), name(std::move(object_name)) {}

    std::string str() const {
        if (ns.empty()) {
            return name;
        }
        return ns + "/" + name;
    }

    bool empty() const { return name.empty(); }

    bool operator==(const ObjectKey& other) const {
        return ns == other.ns && name == other.name;
    }
    bool operator!=(const ObjectKey& other) const { return !(*this == other); }
    bool operator<(const ObjectKey& other) const {
        return std::tie(ns, name) < std::tie(other.ns, other.name);
    }
};

inline std::ostream& operator<<(std::ostream& os, const ObjectKey& key) {
    return os << key.str();
}

} // namespace gsb::cp
