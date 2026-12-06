#include "dht/brick.hpp"

#include <utility>

namespace dht {

Brick::Brick(SubvolId id) : id_(id) {}

bool Brick::put_data(const std::string& path, std::string payload,
                     FileAttrs attrs, std::uint64_t version) const {
  std::lock_guard<std::mutex> guard(mutex_);
  StoredObject object;
  object.kind = ObjectKind::kData;
  object.payload = std::move(payload);
  object.attrs = attrs;
  object.version = version;
  objects_.insert_or_assign(path, std::move(object));
  return true;
}

bool Brick::put_linkto(const std::string& path, SubvolId target,
                       std::uint64_t link_gen, FileAttrs sticky_attrs) const {
  std::lock_guard<std::mutex> guard(mutex_);
  StoredObject object;
  object.kind = ObjectKind::kLinkto;
  object.attrs = sticky_attrs;
  object.link_target = target;
  object.link_gen = link_gen;
  objects_.insert_or_assign(path, std::move(object));
  return true;
}

bool Brick::put_staging(const std::string& key, StoredObject object) const {
  std::lock_guard<std::mutex> guard(mutex_);
  object.kind = ObjectKind::kStaging;
  objects_.insert_or_assign(key, std::move(object));
  return true;
}

std::optional<StoredObject> Brick::get(const std::string& path) const {
  std::lock_guard<std::mutex> guard(mutex_);
  auto found = objects_.find(path);
  if (found == objects_.end()) {
    return std::nullopt;
  }
  return found->second;
}

bool Brick::exists(const std::string& path) const {
  std::lock_guard<std::mutex> guard(mutex_);
  return objects_.find(path) != objects_.end();
}

bool Brick::erase(const std::string& path) const {
  std::lock_guard<std::mutex> guard(mutex_);
  return objects_.erase(path) > 0U;
}

std::optional<Brick::AppendResult> Brick::append(
    const std::string& path, const std::string& chunk) const {
  std::lock_guard<std::mutex> guard(mutex_);
  auto found = objects_.find(path);
  if (found == objects_.end() || found->second.kind != ObjectKind::kData) {
    return std::nullopt;
  }
  found->second.payload += chunk;
  ++found->second.version;
  AppendResult result;
  result.size = static_cast<std::uint64_t>(found->second.payload.size());
  result.version = found->second.version;
  return result;
}

bool Brick::local_rename(const std::string& from,
                         const std::string& to) const {
  std::lock_guard<std::mutex> guard(mutex_);
  auto source = objects_.find(from);
  if (source == objects_.end()) {
    return false;
  }
  if (objects_.find(to) != objects_.end()) {
    return false;
  }
  StoredObject moved = std::move(source->second);
  objects_.erase(source);
  objects_.emplace(to, std::move(moved));
  return true;
}

std::vector<std::pair<std::string, StoredObject>> Brick::list_data() const {
  std::lock_guard<std::mutex> guard(mutex_);
  std::vector<std::pair<std::string, StoredObject>> result;
  result.reserve(objects_.size());
  for (const auto& entry : objects_) {
    if (entry.second.kind != ObjectKind::kStaging) {
      result.emplace_back(entry.first, entry.second);
    }
  }
  return result;
}

std::size_t Brick::object_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  return objects_.size();
}

std::size_t Brick::staging_count() const {
  std::lock_guard<std::mutex> guard(mutex_);
  std::size_t total = 0U;
  for (const auto& entry : objects_) {
    if (entry.second.kind == ObjectKind::kStaging) {
      ++total;
    }
  }
  return total;
}

std::size_t Brick::purge_staging() const {
  std::lock_guard<std::mutex> guard(mutex_);
  std::size_t removed = 0U;
  for (auto it = objects_.begin(); it != objects_.end();) {
    if (it->second.kind == ObjectKind::kStaging) {
      it = objects_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  return removed;
}

}  // namespace dht
