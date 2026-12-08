#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace hot_handle {

inline constexpr std::chrono::milliseconds kDefaultSettledTimeout{10'000};

// A single hazard slot is published by one reader thread while it validates
// the pointer loaded from the atomic publication slot.
class HazardSlot {
public:
  std::atomic<const void*> protected_pointer{nullptr};
  HazardSlot* domain_next = nullptr;
};

// Registry of hazard slots. Registration and removal are cold-path operations.
// Reader acquisition only performs atomic stores/loads on its own slot.
class HazardDomain {
public:
  static HazardDomain& global() {
    static HazardDomain instance;
    return instance;
  }

  void add(HazardSlot& slot) {
    std::lock_guard<std::mutex> lock(mutex_);
    slot.domain_next = head_;
    head_ = &slot;
  }

  void remove(HazardSlot& slot) {
    std::lock_guard<std::mutex> lock(mutex_);
    HazardSlot** link = &head_;
    while (*link != &slot) {
      if (*link == nullptr) {
        return;
      }
      link = &(*link)->domain_next;
    }
    *link = slot.domain_next;
    slot.domain_next = nullptr;
  }

  bool protects(const void* pointer) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (HazardSlot* slot = head_; slot != nullptr; slot = slot->domain_next) {
      if (slot->protected_pointer.load(std::memory_order_acquire) == pointer) {
        return true;
      }
    }
    return false;
  }

private:
  mutable std::mutex mutex_;
  HazardSlot* head_ = nullptr;
};

// Per-worker-thread hazard registration. Create one long-lived context per
// worker and reuse its slot for every snapshot acquisition.
class ReaderContext {
public:
  explicit ReaderContext(HazardDomain& domain) : domain_(domain) {
    domain_.add(slot_);
  }

  ~ReaderContext() {
    slot_.protected_pointer.store(nullptr, std::memory_order_seq_cst);
    domain_.remove(slot_);
  }

  ReaderContext(const ReaderContext&) = delete;
  ReaderContext& operator=(const ReaderContext&) = delete;

  HazardSlot& slot() noexcept { return slot_; }

private:
  HazardSlot slot_;
  HazardDomain& domain_;
};

template <class Payload>
struct DefaultPhysicalReleaser {
  // The payload destructor runs immediately after this call when the version
  // control block is deleted by the deferred physical reaper.
  void release(Payload&) noexcept {}
};

template <class Payload>
struct HandleVersion {
  Payload payload;
  std::atomic<std::uint32_t> strong_refs{1};
  std::atomic<HandleVersion*> retired_next{nullptr};
  std::atomic<HandleVersion*> physical_next{nullptr};

  explicit HandleVersion(Payload value) : payload(std::move(value)) {}
};

template <class Payload, class Releaser>
class Snapshot;

// Lock-free publication and lifetime manager for an immutable handle set.
//
// The publication pointer is an atomic pointer to a HandleVersion. A snapshot
// adds an intrusive strong reference after a hazard-protected validation.
// Retired versions first pass hazard scanning, then release the publisher's
// anchor reference. When the final strong reference disappears, the version
// is moved onto the deferred physical-unregister queue and destroyed by the
// background reaper (or drained during shutdown).
template <class Payload, class Releaser = DefaultPhysicalReleaser<Payload>>
class HandlePublisher {
public:
  using PayloadType = Payload;
  using ReleaserType = Releaser;
  using Version = HandleVersion<Payload>;
  using SnapshotType = Snapshot<Payload, Releaser>;

  static_assert(std::atomic<Version*>::is_always_lock_free,
                "the publication pointer must remain lock-free");

  explicit HandlePublisher(Releaser releaser = Releaser{},
                           HazardDomain& hazards = HazardDomain::global());
  ~HandlePublisher();

  HandlePublisher(const HandlePublisher&) = delete;
  HandlePublisher& operator=(const HandlePublisher&) = delete;

  HazardDomain& hazards() noexcept { return hazards_; }

  // Publishes a new immutable handle set. Publication and snapshot acquisition
  // are separate operations; worker threads call acquire() while searching.
  void publish(Payload payload);

  // Acquires a consistent snapshot. The fast path contains only atomic
  // operations and never blocks on the reaper or another reader.
  SnapshotType acquire(HazardSlot& hazard) noexcept;

  // Waits for retired anchors to be processed and all already-queued physical
  // cleanups to finish. Snapshots still held by callers intentionally keep
  // their versions alive.
  bool wait_settled(
      std::chrono::milliseconds timeout = kDefaultSettledTimeout) {
    std::unique_lock<std::mutex> lock(settled_mutex_);
    return settled_cv_.wait_for(lock, timeout, [this] {
      return retired_unresolved_.load(std::memory_order_acquire) == 0 &&
             physical_pending_.load(std::memory_order_acquire) == 0;
    });
  }

  // Stops the background reaper and releases the active version. All snapshots
  // and ReaderContext objects must be destroyed before this call returns (normally
  // by joining worker threads before the publisher goes out of scope).
  void shutdown() noexcept;

private:
  friend class Snapshot<Payload, Releaser>;

  Releaser releaser_;
  HazardDomain& hazards_;
  std::atomic<Version*> active_{nullptr};

  std::atomic<Version*> retired_top_{nullptr};
  std::atomic<Version*> physical_top_{nullptr};
  std::atomic<std::size_t> retired_unresolved_{0};
  std::atomic<std::size_t> physical_pending_{0};

  std::mutex wake_mutex_;
  std::condition_variable wake_cv_;
  std::mutex settled_mutex_;
  std::condition_variable settled_cv_;

  std::atomic<bool> stop_requested_{false};
  std::atomic<bool> shutdown_started_{false};
  std::thread reaper_thread_;

  void wake_reaper() {
    std::lock_guard<std::mutex> lock(wake_mutex_);
    wake_cv_.notify_one();
  }

  void notify_settled() {
    std::lock_guard<std::mutex> lock(settled_mutex_);
    settled_cv_.notify_all();
  }

  void enqueue_retired(Version* version) noexcept {
    retired_unresolved_.fetch_add(1, std::memory_order_acq_rel);
    Version* old_top = retired_top_.load(std::memory_order_acquire);
    do {
      version->retired_next.store(old_top, std::memory_order_relaxed);
    } while (!retired_top_.compare_exchange_weak(
        old_top, version, std::memory_order_release,
        std::memory_order_acquire));
    wake_reaper();
  }

  void enqueue_physical(Version* version) noexcept {
    physical_pending_.fetch_add(1, std::memory_order_acq_rel);
    Version* old_top = physical_top_.load(std::memory_order_acquire);
    do {
      version->physical_next.store(old_top, std::memory_order_relaxed);
    } while (!physical_top_.compare_exchange_weak(
        old_top, version, std::memory_order_release,
        std::memory_order_acquire));
    wake_reaper();
  }

  // Releases one strong reference. The initial reference is the publisher's
  // anchor; every Snapshot contributes one additional reference.
  void release_version_ref(Version* version) noexcept {
    const std::uint32_t previous =
        version->strong_refs.fetch_sub(1, std::memory_order_acq_rel);
    if (previous == 1) {
      enqueue_physical(version);
    }
  }

  void destroy_physical_version(Version* version) noexcept {
    releaser_.release(version->payload);
    delete version;
  }

  void process_physical_batch() noexcept {
    Version* batch =
        physical_top_.exchange(nullptr, std::memory_order_acq_rel);
    bool processed_any = false;
    while (batch != nullptr) {
      Version* next =
          batch->physical_next.load(std::memory_order_relaxed);
      destroy_physical_version(batch);
      physical_pending_.fetch_sub(1, std::memory_order_acq_rel);
      processed_any = true;
      batch = next;
    }
    if (processed_any) {
      notify_settled();
    }
  }

  void drain_retired_batch(std::vector<Version*>& pending) noexcept {
    Version* batch =
        retired_top_.exchange(nullptr, std::memory_order_acq_rel);
    while (batch != nullptr) {
      Version* next =
          batch->retired_next.load(std::memory_order_relaxed);
      pending.push_back(batch);
      batch = next;
    }
  }

  void process_retired_pending(std::vector<Version*>& pending) noexcept {
    std::vector<Version*> protected_versions;
    protected_versions.reserve(pending.size());

    for (Version* version : pending) {
      if (hazards_.protects(static_cast<const void*>(version))) {
        protected_versions.push_back(version);
        continue;
      }

      release_version_ref(version);
      retired_unresolved_.fetch_sub(1, std::memory_order_acq_rel);
      notify_settled();
    }

    pending.swap(protected_versions);
  }

  void reaper_main() noexcept {
    std::vector<Version*> pending;
    constexpr auto poll_interval = std::chrono::microseconds(250);

    while (true) {
      drain_retired_batch(pending);
      process_retired_pending(pending);
      process_physical_batch();

      if (stop_requested_.load(std::memory_order_acquire) &&
          pending.empty() &&
          retired_top_.load(std::memory_order_acquire) == nullptr &&
          physical_top_.load(std::memory_order_acquire) == nullptr) {
        break;
      }

      std::unique_lock<std::mutex> lock(wake_mutex_);
      wake_cv_.wait_for(lock, poll_interval, [this, &pending] {
        return stop_requested_.load(std::memory_order_acquire) ||
               retired_top_.load(std::memory_order_acquire) != nullptr ||
               physical_top_.load(std::memory_order_acquire) != nullptr ||
               !pending.empty();
      });
    }
  }
};

// An intrusive strong reference to an immutable published version.
template <class Payload, class Releaser = DefaultPhysicalReleaser<Payload>>
class Snapshot {
public:
  Snapshot() noexcept : version_(nullptr), publisher_(nullptr) {}
  Snapshot(const Snapshot& other) noexcept;
  Snapshot(Snapshot&& other) noexcept;
  ~Snapshot();

  Snapshot& operator=(const Snapshot& other) noexcept;
  Snapshot& operator=(Snapshot&& other) noexcept;

  void reset() noexcept;
  bool valid() const noexcept { return version_ != nullptr; }

  const Payload& operator*() const noexcept { return version_->payload; }
  const Payload* operator->() const noexcept { return &version_->payload; }
  const Payload& payload() const noexcept { return version_->payload; }

private:
  using Publisher = HandlePublisher<Payload, Releaser>;
  using Version = HandleVersion<Payload>;

  friend Publisher;
  Snapshot(Version* version, Publisher* publisher) noexcept;
  void retain() noexcept;

  Version* version_ = nullptr;
  Publisher* publisher_ = nullptr;
};

template <class Payload, class Releaser>
HandlePublisher<Payload, Releaser>::HandlePublisher(
    Releaser releaser, HazardDomain& hazards)
    : releaser_(std::move(releaser)), hazards_(hazards) {
  reaper_thread_ = std::thread([this] { reaper_main(); });
}

template <class Payload, class Releaser>
HandlePublisher<Payload, Releaser>::~HandlePublisher() {
  shutdown();
}

template <class Payload, class Releaser>
void HandlePublisher<Payload, Releaser>::shutdown() noexcept {
  bool expected = false;
  if (!shutdown_started_.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel,
          std::memory_order_acquire)) {
    return;
  }

  // Drop the active anchor while the reaper is still running. Any final
  // physical node is therefore drained and deleted by the joined reaper.
  Version* current = active_.exchange(nullptr, std::memory_order_seq_cst);
  if (current != nullptr) {
    release_version_ref(current);
  }

  stop_requested_.store(true, std::memory_order_release);
  wake_reaper();
  if (reaper_thread_.joinable()) {
    reaper_thread_.join();
  }
}

template <class Payload, class Releaser>
void HandlePublisher<Payload, Releaser>::publish(Payload payload) {
  Version* version = new Version(std::move(payload));
  Version* previous = active_.exchange(version, std::memory_order_seq_cst);
  if (previous != nullptr) {
    enqueue_retired(previous);
  }
}

template <class Payload, class Releaser>
typename HandlePublisher<Payload, Releaser>::SnapshotType
HandlePublisher<Payload, Releaser>::acquire(HazardSlot& hazard) noexcept {
  while (true) {
    Version* candidate = active_.load(std::memory_order_seq_cst);
    if (candidate == nullptr) {
      return SnapshotType{};
    }

    // Publish the hazard before validating the publication slot. If the slot
    // changed, the candidate must not be dereferenced or ref-counted.
    hazard.protected_pointer.store(candidate, std::memory_order_seq_cst);
    Version* confirmed = active_.load(std::memory_order_seq_cst);
    if (confirmed != candidate) {
      hazard.protected_pointer.store(nullptr, std::memory_order_seq_cst);
      continue;
    }

    // The Snapshot constructor performs the single strong-reference increment
    // while this hazard is still published.
    SnapshotType snapshot(candidate, this);
    hazard.protected_pointer.store(nullptr, std::memory_order_seq_cst);
    return snapshot;
  }
}

template <class Payload, class Releaser>
Snapshot<Payload, Releaser>::Snapshot(Version* version, Publisher* publisher)
    noexcept : version_(version), publisher_(publisher) {
  retain();
}

template <class Payload, class Releaser>
void Snapshot<Payload, Releaser>::retain() noexcept {
  if (version_ != nullptr) {
    version_->strong_refs.fetch_add(1, std::memory_order_acq_rel);
  }
}

template <class Payload, class Releaser>
Snapshot<Payload, Releaser>::Snapshot(const Snapshot& other) noexcept
    : version_(other.version_), publisher_(other.publisher_) {
  retain();
}

template <class Payload, class Releaser>
Snapshot<Payload, Releaser>::Snapshot(Snapshot&& other) noexcept
    : version_(other.version_), publisher_(other.publisher_) {
  other.version_ = nullptr;
  other.publisher_ = nullptr;
}

template <class Payload, class Releaser>
Snapshot<Payload, Releaser>::~Snapshot() {
  reset();
}

template <class Payload, class Releaser>
Snapshot<Payload, Releaser>& Snapshot<Payload, Releaser>::operator=(
    const Snapshot& other) noexcept {
  if (this != &other) {
    reset();
    version_ = other.version_;
    publisher_ = other.publisher_;
    retain();
  }
  return *this;
}

template <class Payload, class Releaser>
Snapshot<Payload, Releaser>& Snapshot<Payload, Releaser>::operator=(
    Snapshot&& other) noexcept {
  if (this != &other) {
    reset();
    version_ = std::exchange(other.version_, nullptr);
    publisher_ = std::exchange(other.publisher_, nullptr);
  }
  return *this;
}

template <class Payload, class Releaser>
void Snapshot<Payload, Releaser>::reset() noexcept {
  Version* version = version_;
  if (version == nullptr) {
    return;
  }
  Publisher* publisher = publisher_;
  version_ = nullptr;
  publisher_ = nullptr;
  publisher->release_version_ref(version);
}

}  // namespace hot_handle
