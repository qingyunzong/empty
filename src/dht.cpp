#include "dht/dht.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace dht {
namespace {

constexpr unsigned kMaxForwardHops = 16U;
constexpr unsigned kMaxRebalancePasses = 8U;

FileAttrs linkto_attrs() {
  FileAttrs attrs;
  attrs.mode = kStickyLinktoMode;
  return attrs;
}

std::string staging_key(const std::string& path) {
  return path + kRebalanceTmpSuffix;
}

}  // namespace

DhtVolume::DhtVolume(std::size_t initial_bricks) {
  if (initial_bricks == 0U) {
    throw std::invalid_argument("DhtVolume requires at least one brick");
  }
  bricks_.reserve(initial_bricks);
  for (std::size_t index = 0U; index < initial_bricks; ++index) {
    bricks_.push_back(
        std::make_unique<Brick>(static_cast<SubvolId>(index)));
  }
  layout_ = make_layout(initial_bricks, 1U);
}

std::mutex& DhtVolume::path_lock(const std::string& path) const {
  std::lock_guard<std::mutex> guard(path_registry_mutex_);
  auto& slot = path_locks_[path];
  if (!slot) {
    slot = std::make_unique<std::mutex>();
  }
  return *slot;
}

std::uint64_t DhtVolume::next_generation_locked(const std::string& path) {
  ++namespace_seq_;
  std::uint64_t& generation = path_generation_[path];
  generation = namespace_seq_;
  return generation;
}

DhtVolume::Scan DhtVolume::locate_locked(const std::string& path,
                                         std::uint32_t hash) {
  Scan scan;
  scan.location.hashed = route_hash(layout_, hash);

  const auto generation_it = path_generation_.find(path);
  const std::uint64_t current_gen =
      generation_it == path_generation_.end() ? 0U : generation_it->second;

  SubvolId current = scan.location.hashed;
  SubvolId first_link_brick = kInvalidSubvol;
  for (unsigned hop = 0U; hop < kMaxForwardHops; ++hop) {
    if (current == kInvalidSubvol ||
        static_cast<std::size_t>(current) >= bricks_.size()) {
      break;
    }
    std::optional<StoredObject> object = bricks_[current]->get(path);
    if (!object.has_value()) {
      break;
    }

    if (object->kind == ObjectKind::kData) {
      scan.location.cached = current;
      scan.location.hops = hop;
      if (hop > 0U) {
        scan.location.via_linkto_on = first_link_brick;
      }
      return scan;
    }
    if (object->kind == ObjectKind::kStaging) {
      return scan;  // staging copies are namespace-invisible
    }

    // Reject generation/version drift and dangling forward targets.
    const bool stale_gen = object->link_gen != current_gen;
    const bool dangling =
        object->link_target == kInvalidSubvol ||
        static_cast<std::size_t>(object->link_target) >= bricks_.size() ||
        !bricks_[object->link_target]->exists(path);
    if (stale_gen || dangling) {
      bricks_[current]->erase(path);
      ++scan.stale_removed;
      break;
    }

    if (hop == 0U) {
      first_link_brick = current;
    }
    current = object->link_target;
  }

  // Hashed-brick walk missed (fresh fix-layout has not materialized a
  // linkto yet, or the pointer was just reaped). Fall back to a cached
  // subvolume broadcast, then lazily create the missing linkto so later
  // lookups are single-hop — the GlusterFS dht_lookup fallback behaviour.
  for (const auto& brick : bricks_) {
    std::optional<StoredObject> object = brick->get(path);
    if (object.has_value() && object->kind == ObjectKind::kData) {
      scan.location.cached = brick->id();
      if (brick->id() != scan.location.hashed &&
          scan.location.hashed != kInvalidSubvol) {
        const auto live_generation = path_generation_.find(path);
        const bool link_present =
            bricks_[scan.location.hashed]->get(path).has_value();
        if (!link_present) {
          FileAttrs attrs;
          attrs.mode = kStickyLinktoMode;
          const std::uint64_t link_gen =
              live_generation == path_generation_.end()
                  ? next_generation_locked(path)
                  : live_generation->second;
          bricks_[scan.location.hashed]->put_linkto(path, brick->id(),
                                                    link_gen, attrs);
        }
        scan.location.via_linkto_on = scan.location.hashed;
      }
      return scan;
    }
  }
  return scan;
}

void DhtVolume::erase_all_links_locked(const std::string& path) {
  for (auto& brick : bricks_) {
    std::optional<StoredObject> object = brick->get(path);
    if (object.has_value() && object->kind == ObjectKind::kLinkto) {
      brick->erase(path);
    }
  }
}

std::size_t DhtVolume::brick_count() const {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  return bricks_.size();
}

std::uint64_t DhtVolume::layout_generation() const {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  return layout_.gen;
}

Layout DhtVolume::layout_snapshot() const {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  return layout_;
}

LayoutReport DhtVolume::check_layout() const {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  return validate_layout(layout_, bricks_.size());
}

OpStatus DhtVolume::install_layout(const Layout& layout) {
  LayoutReport report = validate_layout(layout, layout.intervals.size());
  if (!report.healthy() || layout.intervals.size() != bricks_.size()) {
    return OpStatus::kLayoutError;
  }
  std::lock_guard<std::mutex> guard(meta_mutex_);
  layout_ = layout;
  return OpStatus::kOk;
}

bool DhtVolume::heal_layout_if_needed() {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  LayoutReport report = validate_layout(layout_, bricks_.size());
  if (report.healthy()) {
    return false;
  }
  const std::uint64_t generation = layout_.gen;
  layout_ = heal_layout(layout_, bricks_.size());
  layout_.gen = generation + 1U;
  return true;
}

void DhtVolume::add_bricks(std::size_t count) {
  if (count == 0U) {
    return;
  }
  std::lock_guard<std::mutex> guard(meta_mutex_);
  const std::size_t new_count = bricks_.size() + count;
  const SubvolId first_new = static_cast<SubvolId>(bricks_.size());
  for (SubvolId id = first_new; static_cast<std::size_t>(id) < new_count;
       ++id) {
    bricks_.push_back(std::make_unique<Brick>(id));
  }
  layout_ = make_layout(new_count, layout_.gen + 1U);
}

void DhtVolume::remove_bricks(std::size_t count) {
  if (count == 0U) {
    return;
  }
  std::lock_guard<std::mutex> guard(meta_mutex_);
  if (count >= bricks_.size()) {
    throw std::invalid_argument("cannot remove every brick");
  }
  const std::size_t new_count = bricks_.size() - count;
  for (std::size_t index = new_count; index < bricks_.size(); ++index) {
    if (bricks_[index]->object_count() != 0U) {
      throw std::runtime_error(
          "remove-brick refused: migrate data off the brick first");
    }
  }
  bricks_.resize(new_count);
  layout_ = make_layout(new_count, layout_.gen + 1U);
}

SubvolId DhtVolume::hashed_subvol(const std::string& path) const {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  return route_hash(layout_, hash_name(path));
}

OpResult DhtVolume::create(const std::string& path, FileAttrs attrs) {
  std::lock_guard<std::mutex> path_guard(path_lock(path));
  const std::uint32_t hash = hash_name(path);
  std::lock_guard<std::mutex> guard(meta_mutex_);
  const SubvolId hashed = route_hash(layout_, hash);
  Scan existing = locate_locked(path, hash);
  if (existing.location.found()) {
    OpResult result;
    result.status = OpStatus::kExists;
    result.location = existing.location;
    result.stale_links_removed = existing.stale_removed;
    return result;
  }
  // Ghost guard: refuse if any brick already carries a data copy.
  for (const auto& brick : bricks_) {
    std::optional<StoredObject> object = brick->get(path);
    if (object.has_value() && object->kind == ObjectKind::kData) {
      OpResult result;
      result.status = OpStatus::kConflict;
      result.stale_links_removed = existing.stale_removed;
      return result;
    }
  }
  erase_all_links_locked(path);

  const std::uint64_t generation = next_generation_locked(path);
  bricks_[hashed]->put_data(path, std::string{}, attrs, generation);
  Scan created = locate_locked(path, hash);
  OpResult result;
  result.location = created.location;
  result.version = generation;
  result.size = 0U;
  result.stale_links_removed = existing.stale_removed;
  return result;
}

OpResult DhtVolume::unlink(const std::string& path) {
  std::lock_guard<std::mutex> path_guard(path_lock(path));
  const std::uint32_t hash = hash_name(path);
  std::lock_guard<std::mutex> guard(meta_mutex_);
  Scan scan = locate_locked(path, hash);
  if (!scan.location.found()) {
    OpResult result;
    result.status = OpStatus::kNotFound;
    result.location = scan.location;
    result.stale_links_removed = scan.stale_removed;
    return result;
  }
  for (auto& brick : bricks_) {
    brick->erase(path);
  }
  path_generation_.erase(path);
  Scan gone = locate_locked(path, hash);
  OpResult result;
  result.location = gone.location;
  result.stale_links_removed = scan.stale_removed;
  return result;
}

OpResult DhtVolume::rename(const std::string& from, const std::string& to) {
  if (from == to) {
    return lookup(from);
  }
  std::mutex& lock_from = path_lock(from);
  std::mutex& lock_to = path_lock(to);
  std::mutex* first = &lock_from;
  std::mutex* second = &lock_to;
  if (first > second) {
    std::swap(first, second);
  }
  std::lock_guard<std::mutex> guard_a(*first);
  std::unique_lock<std::mutex> guard_b;
  if (first != second) {
    guard_b = std::unique_lock<std::mutex>(*second);
  }

  std::lock_guard<std::mutex> meta(meta_mutex_);
  const std::uint32_t from_hash = hash_name(from);
  const std::uint32_t to_hash = hash_name(to);
  Scan source = locate_locked(from, from_hash);
  if (!source.location.found()) {
    OpResult result;
    result.status = OpStatus::kNotFound;
    result.location = source.location;
    result.stale_links_removed = source.stale_removed;
    return result;
  }
  Scan target = locate_locked(to, to_hash);
  if (target.location.found()) {
    OpResult result;
    result.status = OpStatus::kExists;
    result.location = target.location;
    result.stale_links_removed =
        source.stale_removed + target.stale_removed;
    return result;
  }

  const SubvolId source_brick = source.location.cached;
  const SubvolId dest_hashed = target.location.hashed;
  std::optional<StoredObject> stored = bricks_[source_brick]->get(from);
  if (!stored.has_value()) {
    OpResult result;
    result.status = OpStatus::kNotFound;
    result.stale_links_removed = source.stale_removed;
    return result;
  }

  const std::uint64_t dest_generation = next_generation_locked(to);
  StoredObject moved = *stored;
  moved.version = dest_generation;

  erase_all_links_locked(from);
  erase_all_links_locked(to);
  bricks_[source_brick]->erase(from);

  if (source_brick == dest_hashed) {
    // Same brick: ordinary local rename, no pointer required.
    bricks_[dest_hashed]->put_data(to, std::move(moved.payload),
                                   moved.attrs, dest_generation);
  } else {
    // Data stays on the cached brick under the new name; the hashed brick
    // gets a zero-byte sticky linkto pointing back at the cached brick.
    bricks_[source_brick]->put_data(to, std::move(moved.payload),
                                    moved.attrs, dest_generation);
    bricks_[dest_hashed]->put_linkto(to, source_brick, dest_generation,
                                     linkto_attrs());
  }
  path_generation_.erase(from);

  Scan finished = locate_locked(to, to_hash);
  OpResult result;
  result.location = finished.location;
  result.version = dest_generation;
  result.size = static_cast<std::uint64_t>(moved.payload.size());
  result.stale_links_removed =
      source.stale_removed + target.stale_removed;
  return result;
}

OpResult DhtVolume::append(const std::string& path,
                           const std::string& chunk) {
  std::lock_guard<std::mutex> path_guard(path_lock(path));
  const std::uint32_t hash = hash_name(path);
  std::lock_guard<std::mutex> guard(meta_mutex_);
  Scan scan = locate_locked(path, hash);
  if (!scan.location.found()) {
    OpResult result;
    result.status = OpStatus::kNotFound;
    result.location = scan.location;
    result.stale_links_removed = scan.stale_removed;
    return result;
  }
  auto appended = bricks_[scan.location.cached]->append(path, chunk);
  if (!appended.has_value()) {
    OpResult result;
    result.status = OpStatus::kConflict;
    result.location = scan.location;
    result.stale_links_removed = scan.stale_removed;
    return result;
  }
  OpResult result;
  result.location = scan.location;
  result.version = appended->version;
  result.size = appended->size;
  result.stale_links_removed = scan.stale_removed;
  return result;
}

ReadOutcome DhtVolume::read(const std::string& path) {
  std::lock_guard<std::mutex> path_guard(path_lock(path));
  const std::uint32_t hash = hash_name(path);
  std::lock_guard<std::mutex> guard(meta_mutex_);
  Scan scan = locate_locked(path, hash);
  ReadOutcome outcome;
  outcome.location = scan.location;
  if (!scan.location.found()) {
    outcome.status = OpStatus::kNotFound;
    return outcome;
  }
  outcome.object = bricks_[scan.location.cached]->get(path);
  outcome.status =
      outcome.object.has_value() ? OpStatus::kOk : OpStatus::kNotFound;
  return outcome;
}

OpResult DhtVolume::lookup(const std::string& path) {
  std::lock_guard<std::mutex> path_guard(path_lock(path));
  const std::uint32_t hash = hash_name(path);
  std::lock_guard<std::mutex> guard(meta_mutex_);
  Scan scan = locate_locked(path, hash);
  OpResult result;
  result.status =
      scan.location.found() ? OpStatus::kOk : OpStatus::kNotFound;
  result.location = scan.location;
  result.stale_links_removed = scan.stale_removed;
  if (scan.location.found()) {
    auto object = bricks_[scan.location.cached]->get(path);
    if (object.has_value()) {
      result.version = object->version;
      result.size = static_cast<std::uint64_t>(object->payload.size());
    }
  }
  return result;
}

void DhtVolume::set_migration_hook(MigrationHook hook) {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  migration_hook_ = std::move(hook);
}

void DhtVolume::set_crash_before_commit(bool enabled) {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  crash_before_commit_ = enabled;
}

OpResult DhtVolume::migrate_file(const std::string& path) {
  std::uint64_t staged_version = 0U;
  std::uint64_t staged_size = 0U;
  SubvolId source_brick = kInvalidSubvol;
  SubvolId target_brick = kInvalidSubvol;
  StoredObject snapshot;
  MigrationHook hook;

  {
    std::lock_guard<std::mutex> path_guard(path_lock(path));
    std::lock_guard<std::mutex> guard(meta_mutex_);
    const std::uint32_t hash = hash_name(path);
    Scan scan = locate_locked(path, hash);
    if (!scan.location.found()) {
      OpResult result;
      result.status = OpStatus::kNotFound;
      result.location = scan.location;
      result.stale_links_removed = scan.stale_removed;
      return result;
    }
    source_brick = scan.location.cached;
    target_brick = scan.location.hashed;
    if (source_brick == target_brick) {
      // Already home: clear any stale pointer left behind.
      erase_all_links_locked(path);
      OpResult result;
      result.status = OpStatus::kNoop;
      result.location = scan.location;
      result.stale_links_removed = scan.stale_removed;
      return result;
    }
    auto stored = bricks_[source_brick]->get(path);
    if (!stored.has_value()) {
      OpResult result;
      result.status = OpStatus::kNotFound;
      result.stale_links_removed = scan.stale_removed;
      return result;
    }
    snapshot = *stored;
    staged_version = snapshot.version;
    staged_size = static_cast<std::uint64_t>(snapshot.payload.size());

    // Atomic staging: write to a hidden key on the hashed brick first.
    StoredObject staged = snapshot;
    bricks_[target_brick]->put_staging(staging_key(path), std::move(staged));
    hook = migration_hook_;
  }

  // Unlocked window: a concurrent append/rename/delete can land here. The
  // version+offset re-check below makes the migration abort and resync.
  if (hook) {
    hook(path);
  }
  bool crash_before_commit = false;
  {
    std::lock_guard<std::mutex> guard(meta_mutex_);
    crash_before_commit = crash_before_commit_;
  }
  if (crash_before_commit) {
    // Simulated crash: staging remains on the hashed brick for recovery.
    OpResult result;
    result.status = OpStatus::kBusy;
    result.stale_links_removed = 0U;
    return result;
  }

  std::lock_guard<std::mutex> path_guard(path_lock(path));
  std::lock_guard<std::mutex> guard(meta_mutex_);
  const std::uint32_t hash = hash_name(path);
  Scan scan = locate_locked(path, hash);

  if (!scan.location.found()) {
    // Concurrent delete/unlink: drop the staging copy, no orphan left.
    bricks_[target_brick]->erase(staging_key(path));
    OpResult result;
    result.status = OpStatus::kNotFound;
    result.stale_links_removed = scan.stale_removed;
    return result;
  }
  if (scan.location.cached != source_brick) {
    // A concurrent rename/migration already moved ownership.
    bricks_[target_brick]->erase(staging_key(path));
    OpResult result;
    result.status = OpStatus::kBusy;
    result.location = scan.location;
    result.stale_links_removed = scan.stale_removed;
    return result;
  }
  auto current = bricks_[source_brick]->get(path);
  if (!current.has_value() ||
      current->version != staged_version ||
      static_cast<std::uint64_t>(current->payload.size()) != staged_size) {
    // Concurrent append: discard stale staging, signal resync.
    bricks_[target_brick]->erase(staging_key(path));
    OpResult result;
    result.status = OpStatus::kBusy;
    result.location = scan.location;
    result.stale_links_removed = scan.stale_removed;
    return result;
  }
  if (target_brick != scan.location.hashed) {
    // Layout changed while we were staging; retry against the new ring.
    bricks_[target_brick]->erase(staging_key(path));
    OpResult result;
    result.status = OpStatus::kBusy;
    result.location = scan.location;
    return result;
  }
  // Ghost guard: the destination must never already hold a data copy.
  auto destination = bricks_[target_brick]->get(path);
  if (destination.has_value() && destination->kind == ObjectKind::kData) {
    bricks_[target_brick]->erase(staging_key(path));
    OpResult result;
    result.status = OpStatus::kConflict;
    result.location = scan.location;
    return result;
  }

  // Atomic switch: promote staged payload (with attributes), remove the
  // cached copy, then replace the linkto pointer with nothing (or a fresh
  // direct data object lives exactly where the linkto was).
  StoredObject promoted =
      *bricks_[target_brick]->get(staging_key(path));
  promoted.kind = ObjectKind::kData;
  bricks_[target_brick]->erase(staging_key(path));
  bricks_[target_brick]->erase(path);  // drop old linkto if present
  bricks_[target_brick]->put_data(path, std::move(promoted.payload),
                                  promoted.attrs, promoted.version);
  bricks_[source_brick]->erase(path);

  Scan done = locate_locked(path, hash);
  OpResult result;
  result.status = OpStatus::kOk;
  result.location = done.location;
  result.version = staged_version;
  result.size = staged_size;
  result.stale_links_removed = scan.stale_removed;
  return result;
}

std::vector<std::pair<std::string, SubvolId>>
DhtVolume::snapshot_mismatched_locked() {
  std::vector<std::pair<std::string, SubvolId>> mismatched;
  for (const auto& brick : bricks_) {
    for (const auto& entry : brick->list_data()) {
      const std::string& path = entry.first;
      if (entry.second.kind != ObjectKind::kData) {
        continue;
      }
      const SubvolId hashed = route_hash(layout_, hash_name(path));
      if (hashed != brick->id()) {
        mismatched.emplace_back(path, brick->id());
      }
    }
  }
  return mismatched;
}

std::size_t DhtVolume::recover_staging() {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  std::size_t removed = 0U;
  for (auto& brick : bricks_) {
    removed += brick->purge_staging();
  }
  return removed;
}

RebalanceStats DhtVolume::rebalance() {
  RebalanceStats stats;
  stats.staging_purged = recover_staging();

  unsigned pass = 0U;
  while (pass < kMaxRebalancePasses) {
    ++pass;
    std::vector<std::string> batch;
    {
      std::lock_guard<std::mutex> guard(meta_mutex_);
      stats.layout_gen = layout_.gen;
      auto mismatched = snapshot_mismatched_locked();
      if (mismatched.empty()) {
        break;
      }
      batch.reserve(mismatched.size());
      for (const auto& item : mismatched) {
        batch.push_back(item.first);
      }
    }

    bool busy = false;
    for (const std::string& path : batch) {
      ++stats.scanned;
      OpResult outcome = migrate_file(path);
      stats.stale_links_removed += outcome.stale_links_removed;
      switch (outcome.status) {
        case OpStatus::kOk:
          ++stats.migrated;
          break;
        case OpStatus::kNoop:
          ++stats.already_placed;
          break;
        case OpStatus::kBusy:
          busy = true;
          ++stats.retried_busy;
          break;
        case OpStatus::kConflict:
          ++stats.conflicts;
          break;
        case OpStatus::kNotFound:
        case OpStatus::kExists:
        case OpStatus::kLayoutError:
          break;
      }
    }
    if (!busy) {
      break;
    }
  }
  stats.passes = pass;
  return stats;
}

std::optional<SubvolId> DhtVolume::cached_subvol(const std::string& path) {
  std::lock_guard<std::mutex> path_guard(path_lock(path));
  std::lock_guard<std::mutex> guard(meta_mutex_);
  Scan scan = locate_locked(path, hash_name(path));
  if (!scan.location.found()) {
    return std::nullopt;
  }
  return scan.location.cached;
}

std::size_t DhtVolume::count_data_copies(const std::string& path) {
  std::lock_guard<std::mutex> path_guard(path_lock(path));
  std::lock_guard<std::mutex> guard(meta_mutex_);
  std::size_t copies = 0U;
  for (const auto& brick : bricks_) {
    auto object = brick->get(path);
    if (object.has_value() && object->kind == ObjectKind::kData) {
      ++copies;
    }
  }
  return copies;
}

std::size_t DhtVolume::total_data_objects() {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  std::size_t total = 0U;
  for (const auto& brick : bricks_) {
    for (const auto& entry : brick->list_data()) {
      if (entry.second.kind == ObjectKind::kData) {
        ++total;
      }
    }
  }
  return total;
}

std::size_t DhtVolume::total_linkto_objects() {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  std::size_t total = 0U;
  for (const auto& brick : bricks_) {
    for (const auto& entry : brick->list_data()) {
      if (entry.second.kind == ObjectKind::kLinkto) {
        ++total;
      }
    }
  }
  return total;
}

std::size_t DhtVolume::total_staging_objects() {
  std::lock_guard<std::mutex> guard(meta_mutex_);
  std::size_t total = 0U;
  for (const auto& brick : bricks_) {
    total += brick->staging_count();
  }
  return total;
}

const char* to_string(OpStatus status) {
  switch (status) {
    case OpStatus::kOk:
      return "ok";
    case OpStatus::kNotFound:
      return "not-found";
    case OpStatus::kExists:
      return "exists";
    case OpStatus::kBusy:
      return "busy";
    case OpStatus::kConflict:
      return "conflict";
    case OpStatus::kNoop:
      return "noop";
    case OpStatus::kLayoutError:
      return "layout-error";
  }
  return "unknown";
}

namespace detail {

void inject_linkto_for_test(DhtVolume& volume, const std::string& path,
                            SubvolId target, std::uint64_t link_gen) {
  std::lock_guard<std::mutex> path_guard(volume.path_lock(path));
  std::lock_guard<std::mutex> guard(volume.meta_mutex_);
  const SubvolId hashed =
      route_hash(volume.layout_, hash_name(path));
  FileAttrs attrs;
  attrs.mode = kStickyLinktoMode;
  volume.bricks_[hashed]->put_linkto(path, target, link_gen, attrs);
}

void inject_data_for_test(DhtVolume& volume, const std::string& path,
                          SubvolId brick, std::uint64_t generation) {
  std::lock_guard<std::mutex> path_guard(volume.path_lock(path));
  std::lock_guard<std::mutex> guard(volume.meta_mutex_);
  FileAttrs attrs;
  attrs.mode = 0100644U;
  volume.bricks_[brick]->put_data(path, std::string{}, attrs, generation);
  volume.path_generation_[path] = generation;
}

void force_layout_for_test(DhtVolume& volume, const Layout& layout) {
  std::lock_guard<std::mutex> guard(volume.meta_mutex_);
  volume.layout_ = layout;
}

}  // namespace detail

}  // namespace dht
