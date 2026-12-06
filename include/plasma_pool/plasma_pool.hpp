#ifndef PLASMA_POOL_PLASMA_POOL_HPP
#define PLASMA_POOL_PLASMA_POOL_HPP

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace plasma_pool {

using ObjectId = std::string;
using ClientId = std::string;
using Digest = std::array<std::uint8_t, 32>;
using SubscriptionId = std::uint64_t;

constexpr std::size_t kDefaultPoolCapacityBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::chrono::milliseconds kWaitForever{-1};
constexpr SubscriptionId kInvalidSubscription = 0;

enum class ObjectState : std::uint8_t {
  Created = 0,
  Sealed = 1,
  Spilling = 2,
  Spilled = 3,
  Evicted = 4,
  Deleted = 5,
};

enum class Status : std::uint8_t {
  Ok = 0,
  InvalidArgument = 1,
  NotFound = 2,
  AlreadyExists = 3,
  AlreadySealed = 4,
  InvalidState = 5,
  Pinned = 6,
  OutOfMemory = 7,
  Timeout = 8,
  Aborted = 9,
  ClientNotFound = 10,
  RefNotFound = 11,
  SpillHookMissing = 12,
  SpillRejected = 13,
  Evicted = 14,
  Spilled = 15,
  Deleted = 16,
  Canceled = 17,
};

const char* ObjectStateName(ObjectState state) noexcept;
const char* StatusName(Status status) noexcept;

struct ObjectInfo {
  ObjectId id;
  ObjectState state = ObjectState::Created;
  std::size_t data_size = 0;
  std::size_t metadata_size = 0;
  std::size_t payload_bytes = 0;
  std::size_t ref_count = 0;
  bool pinned = false;
  Digest digest{};
  std::chrono::steady_clock::time_point created_at;
  std::chrono::steady_clock::time_point sealed_at;
  std::chrono::steady_clock::time_point last_accessed_at;
};

class MutableObjectView {
public:
  MutableObjectView() noexcept = default;

  std::uint8_t* data() const noexcept;
  std::uint8_t* metadata() const noexcept;
  std::size_t data_size() const noexcept;
  std::size_t metadata_size() const noexcept;
  bool valid() const noexcept;

  bool WriteData(const void* source, std::size_t offset,
                 std::size_t length) noexcept;
  bool WriteMetadata(const void* source, std::size_t offset,
                     std::size_t length) noexcept;

private:
  friend class PlasmaObjectPool;
  MutableObjectView(std::uint8_t* data, std::uint8_t* metadata,
                    std::size_t data_size, std::size_t metadata_size) noexcept;

  std::uint8_t* data_ = nullptr;
  std::uint8_t* metadata_ = nullptr;
  std::size_t data_size_ = 0;
  std::size_t metadata_size_ = 0;
};

class ObjectView {
public:
  ObjectView() noexcept = default;

  const std::uint8_t* data() const noexcept;
  const std::uint8_t* metadata() const noexcept;
  std::size_t data_size() const noexcept;
  std::size_t metadata_size() const noexcept;
  const Digest& digest() const noexcept;
  bool valid() const noexcept;

private:
  friend class PlasmaObjectPool;
  ObjectView(const std::uint8_t* data, const std::uint8_t* metadata,
             std::size_t data_size, std::size_t metadata_size,
             const Digest& digest) noexcept;

  const std::uint8_t* data_ = nullptr;
  const std::uint8_t* metadata_ = nullptr;
  std::size_t data_size_ = 0;
  std::size_t metadata_size_ = 0;
  Digest digest_{};
};

struct WaitResult {
  Status status = Status::Timeout;
  std::vector<ObjectId> ready_ids;
  std::vector<ObjectId> failed_ids;
};

using ReadyCallback = std::function<void(const WaitResult&)>;

struct ReadyNotification {
  ReadyCallback callback;
  WaitResult result;
};

struct SpillDescriptor {
  ObjectId id;
  ObjectState state = ObjectState::Sealed;
  std::size_t data_size = 0;
  std::size_t metadata_size = 0;
  const std::uint8_t* data = nullptr;
  const std::uint8_t* metadata = nullptr;
  Digest digest{};
};

using SpillHook = std::function<bool(const SpillDescriptor&)>;

class PlasmaObjectPool;

class ObjectLease {
public:
  ObjectLease() noexcept = default;
  ObjectLease(PlasmaObjectPool& pool, ClientId client, ObjectId object_id,
              ObjectView view) noexcept;
  ~ObjectLease();
  ObjectLease(ObjectLease&& other) noexcept;
  ObjectLease& operator=(ObjectLease&& other) noexcept;
  ObjectLease(const ObjectLease&) = delete;
  ObjectLease& operator=(const ObjectLease&) = delete;

  bool active() const noexcept;
  const ObjectView& view() const noexcept;
  Status release();

private:
  PlasmaObjectPool* pool_ = nullptr;
  ClientId client_;
  ObjectId object_id_;
  ObjectView view_;
  bool active_ = false;
};

class PlasmaObjectPool {
public:
  explicit PlasmaObjectPool(
      std::size_t capacity_bytes = kDefaultPoolCapacityBytes);
  ~PlasmaObjectPool();

  PlasmaObjectPool(const PlasmaObjectPool&) = delete;
  PlasmaObjectPool& operator=(const PlasmaObjectPool&) = delete;

  Status ConnectClient(const ClientId& client);
  Status DisconnectClient(
      const ClientId& client,
      std::size_t* released_reference_count = nullptr,
      std::size_t* released_object_count = nullptr);
  bool IsClientConnected(const ClientId& client) const;

  Status Create(const ObjectId& object_id, std::size_t data_size,
                std::size_t metadata_size,
                MutableObjectView* view = nullptr);
  Status Seal(const ObjectId& object_id, Digest* digest = nullptr);
  Status Abort(const ObjectId& object_id);
  Status Delete(const ObjectId& object_id);

  Status TryGet(const ClientId& client, const ObjectId& object_id,
                ObjectView& view);
  Status Get(const ClientId& client, const ObjectId& object_id,
             ObjectView& view,
             std::chrono::milliseconds timeout = kWaitForever);
  Status Release(const ClientId& client, const ObjectId& object_id);

  Status Wait(const std::vector<ObjectId>& object_ids,
              std::size_t num_ready, std::chrono::milliseconds timeout,
              WaitResult& result);
  SubscriptionId Subscribe(const std::vector<ObjectId>& object_ids,
                           std::size_t num_ready,
                           ReadyCallback callback);
  SubscriptionId SubscribeObject(const ObjectId& object_id,
                                 ReadyCallback callback);
  bool Unsubscribe(SubscriptionId subscription_id);

  Status SetSpillHook(SpillHook hook);
  Status RequestSpill(const ObjectId& object_id);
  Status RequestColdestSpill(ObjectId* selected_id = nullptr);
  Status CompleteSpill(const ObjectId& object_id);
  Status MarkSpilled(const ObjectId& object_id) {
    return CompleteSpill(object_id);
  }
  Status FailSpill(const ObjectId& object_id);
  Status SpillObject(const ObjectId& object_id) {
    return RequestSpill(object_id);
  }

  Status GetInfo(const ObjectId& object_id, ObjectInfo& info) const;
  std::vector<ObjectId> ListObjects() const;
  std::vector<ObjectId> LRUOrder() const;

  std::size_t CapacityBytes() const noexcept;
  std::size_t UsedBytes() const noexcept;
  std::size_t ObjectRefCount(const ObjectId& object_id) const;
  std::size_t ClientRefCount(const ClientId& client,
                             const ObjectId& object_id) const;
  std::size_t ClientTotalRefs(const ClientId& client) const;
  std::size_t EvictionCount() const noexcept;
  std::size_t SpilledCount() const noexcept;

private:
  struct ObjectRecord;
  struct Waiter;

  using Clock = std::chrono::steady_clock;

  bool ValidId(const ObjectId& id) const noexcept;
  bool ValidateSizes(std::size_t data_size, std::size_t metadata_size,
                     std::size_t* payload_size) const noexcept;

  Status PinSealedLocked(const ClientId& client, const ObjectId& object_id,
                         ObjectView& view);
  void EnqueueLRUIfUnpinnedLocked(ObjectRecord& record);
  void EraseLRUIfLinkedLocked(ObjectRecord& record);
  std::size_t ReleaseStorageLocked(ObjectRecord& record);
  bool EvictOldestLocked(std::size_t required_bytes);

  void PopulateWaiterLocked(Waiter& waiter);
  void EvaluateWaiterLocked(Waiter& waiter);
  void FinishWaiterLocked(Waiter& waiter, Status status);
  std::vector<ReadyNotification> NotifyObjectEventLocked(
      const ObjectId& object_id, ObjectState state, Status terminal_status);

  mutable std::mutex mutex_;
  std::size_t capacity_bytes_;
  std::size_t used_bytes_ = 0;
  std::unordered_map<ObjectId, std::shared_ptr<ObjectRecord>> objects_;
  std::unordered_map<ClientId,
                     std::unordered_map<ObjectId, std::size_t>>
      client_refs_;
  std::list<ObjectId> lru_;
  std::condition_variable get_cv_;
  std::unordered_map<SubscriptionId, std::shared_ptr<Waiter>> waiters_;
  SubscriptionId next_subscription_id_ = 1;
  SpillHook spill_hook_;
  std::size_t eviction_count_ = 0;
  std::size_t spilled_count_ = 0;
};

}  // namespace plasma_pool

#endif
