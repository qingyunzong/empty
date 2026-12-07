#include "gsb/cp/store.hpp"

#include <utility>

namespace gsb::cp {

void ObjectCache::upsert(const Object& object) {
    std::lock_guard<std::mutex> lock(mutex_);
    objects_[object.key.str()] = object;
}

bool ObjectCache::erase(const ObjectKey& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    return objects_.erase(key.str()) > 0;
}

std::optional<Object> ObjectCache::get(const ObjectKey& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = objects_.find(key.str());
    if (it == objects_.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool ObjectCache::getByKey(const ObjectKey& key, Object& out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = objects_.find(key.str());
    if (it == objects_.end()) {
        return false;
    }
    out = it->second;
    return true;
}

std::vector<Object> ObjectCache::list() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Object> result;
    result.reserve(objects_.size());
    for (const auto& entry : objects_) {
        result.push_back(entry.second);
    }
    return result;
}

std::vector<ObjectKey> ObjectCache::listKeys() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ObjectKey> result;
    result.reserve(objects_.size());
    for (const auto& entry : objects_) {
        result.push_back(entry.second.key);
    }
    return result;
}

std::size_t ObjectCache::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return objects_.size();
}

void ObjectCache::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    objects_.clear();
}

void ObjectCache::replaceAll(std::vector<Object> objects) {
    std::lock_guard<std::mutex> lock(mutex_);
    objects_.clear();
    for (Object& object : objects) {
        objects_[object.key.str()] = std::move(object);
    }
}

void ObjectCache::applyDelta(const Delta& delta) {
    switch (delta.type) {
    case DeltaType::Added:
    case DeltaType::Updated:
    case DeltaType::Sync:
        upsert(delta.object);
        break;
    case DeltaType::Deleted:
        erase(delta.object.key);
        break;
    }
}

} // namespace gsb::cp
