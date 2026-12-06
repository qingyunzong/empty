#include "plasma_pool/plasma_pool.hpp"

#include <cstring>
#include <limits>
#include <utility>

namespace plasma_pool {

namespace {

const char* StatusNameImpl(Status status) noexcept {
  switch (status) {
    case Status::Ok:
      return "Ok";
    case Status::InvalidArgument:
      return "InvalidArgument";
    case Status::NotFound:
      return "NotFound";
    case Status::AlreadyExists:
      return "AlreadyExists";
    case Status::AlreadySealed:
      return "AlreadySealed";
    case Status::InvalidState:
      return "InvalidState";
    case Status::Pinned:
      return "Pinned";
    case Status::OutOfMemory:
      return "OutOfMemory";
    case Status::Timeout:
      return "Timeout";
    case Status::Aborted:
      return "Aborted";
    case Status::ClientNotFound:
      return "ClientNotFound";
    case Status::RefNotFound:
      return "RefNotFound";
    case Status::SpillHookMissing:
      return "SpillHookMissing";
    case Status::SpillRejected:
      return "SpillRejected";
    case Status::Evicted:
      return "Evicted";
    case Status::Spilled:
      return "Spilled";
    case Status::Deleted:
      return "Deleted";
    case Status::Canceled:
      return "Canceled";
  }
  return "Unknown";
}

bool ContainsId(const std::vector<ObjectId>& ids, const ObjectId& id) {
  return std::find(ids.begin(), ids.end(), id) != ids.end();
}

std::uint32_t Rotr32(std::uint32_t value, unsigned int shift) noexcept {
  return (value >> shift) | (value << (32U - shift));
}

class Sha256Hasher {
 public:
  Sha256Hasher() noexcept { Reset(); }

  void Reset() noexcept {
    state_ = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
              0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    buffer_.fill(0);
    buffer_length_ = 0;
    total_length_ = 0;
  }

  void Update(const std::uint8_t* data, std::size_t length) noexcept {
    if (data == nullptr || length == 0) {
      return;
    }
    for (std::size_t index = 0; index < length; ++index) {
      buffer_[buffer_length_++] = data[index];
      if (buffer_length_ == kBlockSize) {
        Transform(buffer_.data());
        total_length_ += kBlockSize;
        buffer_length_ = 0;
      }
    }
  }

  Digest Final() noexcept {
    const std::uint64_t bit_length = (total_length_ + buffer_length_) * 8U;
    buffer_[buffer_length_] = 0x80U;

    if (buffer_length_ < 56U) {
      for (std::size_t index = buffer_length_ + 1; index < 56U; ++index) {
        buffer_[index] = 0;
      }
    } else {
      for (std::size_t index = buffer_length_ + 1; index < kBlockSize;
           ++index) {
        buffer_[index] = 0;
      }
      Transform(buffer_.data());
      buffer_.fill(0);
    }

    for (unsigned int index = 0; index < 8U; ++index) {
      const unsigned int shift = static_cast<unsigned int>(56 - 8 * index);
      buffer_[56U + index] =
          static_cast<std::uint8_t>((bit_length >> shift) & 0xFFU);
    }
    Transform(buffer_.data());

    Digest digest{};
    for (unsigned int word = 0; word < 8U; ++word) {
      digest[word * 4U] =
          static_cast<std::uint8_t>((state_[word] >> 24) & 0xFFU);
      digest[word * 4U + 1U] =
          static_cast<std::uint8_t>((state_[word] >> 16) & 0xFFU);
      digest[word * 4U + 2U] =
          static_cast<std::uint8_t>((state_[word] >> 8) & 0xFFU);
      digest[word * 4U + 3U] =
          static_cast<std::uint8_t>(state_[word] & 0xFFU);
    }
    return digest;
  }

 private:
  static constexpr std::size_t kBlockSize = 64U;

  static constexpr std::array<std::uint32_t, 64> kRoundConstants = {
      0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U,
      0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
      0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U,
      0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
      0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
      0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
      0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
      0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
      0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U,
      0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
      0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U,
      0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
      0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U,
      0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
      0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
      0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

  void Transform(const std::uint8_t* block) noexcept {
    std::array<std::uint32_t, 64> words{};
    for (unsigned int index = 0; index < 16U; ++index) {
      words[index] =
          (static_cast<std::uint32_t>(block[index * 4U]) << 24) |
          (static_cast<std::uint32_t>(block[index * 4U + 1U]) << 16) |
          (static_cast<std::uint32_t>(block[index * 4U + 2U]) << 8) |
          static_cast<std::uint32_t>(block[index * 4U + 3U]);
    }
    for (unsigned int index = 16U; index < 64U; ++index) {
      const std::uint32_t sigma0 =
          Rotr32(words[index - 15U], 7U) ^ Rotr32(words[index - 15U], 18U) ^
          (words[index - 15U] >> 3);
      const std::uint32_t sigma1 =
          Rotr32(words[index - 2U], 17U) ^ Rotr32(words[index - 2U], 19U) ^
          (words[index - 2U] >> 10);
      words[index] = words[index - 16U] + sigma0 + words[index - 7U] + sigma1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];

    for (unsigned int index = 0; index < 64U; ++index) {
      const std::uint32_t big_sigma1 =
          Rotr32(e, 6U) ^ Rotr32(e, 11U) ^ Rotr32(e, 25U);
      const std::uint32_t choose = (e & f) ^ ((~e) & g);
      const std::uint32_t temp1 =
          h + big_sigma1 + choose + kRoundConstants[index] + words[index];
      const std::uint32_t big_sigma0 =
          Rotr32(a, 2U) ^ Rotr32(a, 13U) ^ Rotr32(a, 22U);
      const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = big_sigma0 + majority;

      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  std::array<std::uint32_t, 8> state_{};
  std::array<std::uint8_t, kBlockSize> buffer_{};
  std::size_t buffer_length_ = 0;
  std::uint64_t total_length_ = 0;
};

}  // namespace

const char* ObjectStateName(ObjectState state) noexcept {
  switch (state) {
    case ObjectState::Created:
      return "PLASMA_CREATED";
    case ObjectState::Sealed:
      return "PLASMA_SEALED";
    case ObjectState::Spilling:
      return "PLASMA_SPILLING";
    case ObjectState::Spilled:
      return "PLASMA_SPILLED";
    case ObjectState::Evicted:
      return "PLASMA_EVICTED";
    case ObjectState::Deleted:
      return "PLASMA_DELETED";
  }
  return "PLASMA_UNKNOWN";
}

const char* StatusName(Status status) noexcept {
  return StatusNameImpl(status);
}

MutableObjectView::MutableObjectView(std::uint8_t* data,
                                     std::uint8_t* metadata,
                                     std::size_t data_size,
                                     std::size_t metadata_size) noexcept
    : data_(data),
      metadata_(metadata),
      data_size_(data_size),
      metadata_size_(metadata_size) {}

std::uint8_t* MutableObjectView::data() const noexcept { return data_; }

std::uint8_t* MutableObjectView::metadata() const noexcept {
  return metadata_;
}

std::size_t MutableObjectView::data_size() const noexcept {
  return data_size_;
}

std::size_t MutableObjectView::metadata_size() const noexcept {
  return metadata_size_;
}

bool MutableObjectView::valid() const noexcept {
  return data_ != nullptr || metadata_ != nullptr;
}

bool MutableObjectView::WriteData(const void* source, std::size_t offset,
                                  std::size_t length) noexcept {
  if (source == nullptr && length != 0) {
    return false;
  }
  if (offset > data_size_ || length > data_size_ - offset) {
    return false;
  }
  if (length != 0) {
    std::memcpy(data_ + offset, source, length);
  }
  return true;
}

bool MutableObjectView::WriteMetadata(const void* source, std::size_t offset,
                                      std::size_t length) noexcept {
  if (source == nullptr && length != 0) {
    return false;
  }
  if (offset > metadata_size_ || length > metadata_size_ - offset) {
    return false;
  }
  if (length != 0) {
    std::memcpy(metadata_ + offset, source, length);
  }
  return true;
}

ObjectView::ObjectView(const std::uint8_t* data,
                       const std::uint8_t* metadata, std::size_t data_size,
                       std::size_t metadata_size,
                       const Digest& digest) noexcept
    : data_(data),
      metadata_(metadata),
      data_size_(data_size),
      metadata_size_(metadata_size),
      digest_(digest) {}

const std::uint8_t* ObjectView::data() const noexcept { return data_; }

const std::uint8_t* ObjectView::metadata() const noexcept {
  return metadata_;
}

std::size_t ObjectView::data_size() const noexcept { return data_size_; }

std::size_t ObjectView::metadata_size() const noexcept {
  return metadata_size_;
}

const Digest& ObjectView::digest() const noexcept { return digest_; }

bool ObjectView::valid() const noexcept { return data_ != nullptr; }

ObjectLease::ObjectLease(PlasmaObjectPool& pool, ClientId client,
                         ObjectId object_id, ObjectView view) noexcept
    : pool_(&pool),
      client_(std::move(client)),
      object_id_(std::move(object_id)),
      view_(std::move(view)),
      active_(true) {}

ObjectLease::~ObjectLease() {
  if (active_ && pool_ != nullptr) {
    pool_->Release(client_, object_id_);
  }
}

ObjectLease::ObjectLease(ObjectLease&& other) noexcept
    : pool_(other.pool_),
      client_(std::move(other.client_)),
      object_id_(std::move(other.object_id_)),
      view_(std::move(other.view_)),
      active_(other.active_) {
  other.pool_ = nullptr;
  other.active_ = false;
}

ObjectLease& ObjectLease::operator=(ObjectLease&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  if (active_ && pool_ != nullptr) {
    pool_->Release(client_, object_id_);
  }
  pool_ = other.pool_;
  client_ = std::move(other.client_);
  object_id_ = std::move(other.object_id_);
  view_ = std::move(other.view_);
  active_ = other.active_;
  other.pool_ = nullptr;
  other.active_ = false;
  return *this;
}

bool ObjectLease::active() const noexcept { return active_; }

const ObjectView& ObjectLease::view() const noexcept { return view_; }

Status ObjectLease::release() {
  if (!active_ || pool_ == nullptr) {
    return Status::RefNotFound;
  }
  const Status status = pool_->Release(client_, object_id_);
  active_ = false;
  return status;
}

struct PlasmaObjectPool::ObjectRecord {
  ObjectId id;
  ObjectState state = ObjectState::Created;
  Status terminal_status = Status::Ok;
  std::vector<std::uint8_t> storage;
  std::size_t data_size = 0;
  std::size_t metadata_size = 0;
  Digest digest{};
  std::size_t ref_count = 0;
  std::list<ObjectId>::iterator lru_iterator;
  bool lru_linked = false;
  Clock::time_point created_at = Clock::now();
  Clock::time_point sealed_at{};
  Clock::time_point last_accessed_at = Clock::now();
};

struct PlasmaObjectPool::Waiter {
  SubscriptionId token = kInvalidSubscription;
  std::vector<ObjectId> ids;
  std::size_t threshold = 1;
  std::condition_variable cv;
  bool finished = false;
  WaitResult result;
  ReadyCallback callback;
};

PlasmaObjectPool::PlasmaObjectPool(std::size_t capacity_bytes)
    : capacity_bytes_(capacity_bytes) {}

PlasmaObjectPool::~PlasmaObjectPool() {
  std::lock_guard<std::mutex> lock(mutex_);
  waiters_.clear();
}

bool PlasmaObjectPool::ValidId(const ObjectId& id) const noexcept {
  return !id.empty();
}

bool PlasmaObjectPool::ValidateSizes(std::size_t data_size,
                                     std::size_t metadata_size,
                                     std::size_t* payload_size) const noexcept {
  if (payload_size == nullptr || (data_size == 0 && metadata_size == 0)) {
    return false;
  }
  if (data_size > std::numeric_limits<std::size_t>::max() - metadata_size) {
    return false;
  }
  *payload_size = data_size + metadata_size;
  return true;
}

Status PlasmaObjectPool::ConnectClient(const ClientId& client) {
  if (!ValidId(client)) {
    return Status::InvalidArgument;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  client_refs_.emplace(client, std::unordered_map<ObjectId, std::size_t>{});
  return Status::Ok;
}

Status PlasmaObjectPool::DisconnectClient(
    const ClientId& client, std::size_t* released_reference_count,
    std::size_t* released_object_count) {
  if (!ValidId(client)) {
    return Status::InvalidArgument;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto client_it = client_refs_.find(client);
  if (client_it == client_refs_.end()) {
    return Status::ClientNotFound;
  }

  std::size_t released_references = 0;
  std::size_t released_objects = 0;
  for (const auto& reference : client_it->second) {
    const ObjectId& object_id = reference.first;
    const std::size_t client_count = reference.second;
    released_references += client_count;

    auto object_it = objects_.find(object_id);
    if (object_it == objects_.end()) {
      continue;
    }
    ObjectRecord& record = *object_it->second;
    if (record.ref_count >= client_count) {
      record.ref_count -= client_count;
    } else {
      record.ref_count = 0;
    }
    if (record.ref_count == 0) {
      EnqueueLRUIfUnpinnedLocked(record);
      ++released_objects;
    }
  }

  client_refs_.erase(client_it);
  if (released_reference_count != nullptr) {
    *released_reference_count = released_references;
  }
  if (released_object_count != nullptr) {
    *released_object_count = released_objects;
  }
  return Status::Ok;
}

bool PlasmaObjectPool::IsClientConnected(const ClientId& client) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return client_refs_.find(client) != client_refs_.end();
}

void PlasmaObjectPool::EnqueueLRUIfUnpinnedLocked(ObjectRecord& record) {
  if (record.state != ObjectState::Sealed || record.ref_count != 0 ||
      record.lru_linked) {
    return;
  }
  lru_.push_back(record.id);
  record.lru_iterator = std::prev(lru_.end());
  record.lru_linked = true;
  record.last_accessed_at = Clock::now();
}

void PlasmaObjectPool::EraseLRUIfLinkedLocked(ObjectRecord& record) {
  if (!record.lru_linked) {
    return;
  }
  lru_.erase(record.lru_iterator);
  record.lru_linked = false;
}

std::size_t PlasmaObjectPool::ReleaseStorageLocked(ObjectRecord& record) {
  const std::size_t bytes = record.storage.size();
  std::vector<std::uint8_t> released;
  record.storage.swap(released);
  return bytes;
}

bool PlasmaObjectPool::EvictOldestLocked(std::size_t required_bytes) {
  while (required_bytes > capacity_bytes_ - used_bytes_ && !lru_.empty()) {
    const ObjectId oldest_id = lru_.front();
    lru_.pop_front();

    auto object_it = objects_.find(oldest_id);
    if (object_it == objects_.end()) {
      continue;
    }
    ObjectRecord& record = *object_it->second;
    if (record.state != ObjectState::Sealed || record.ref_count != 0 ||
        !record.lru_linked) {
      record.lru_linked = false;
      continue;
    }

    record.lru_linked = false;
    const std::size_t freed_bytes = ReleaseStorageLocked(record);
    used_bytes_ -= freed_bytes;
    record.state = ObjectState::Evicted;
    record.terminal_status = Status::Evicted;
    record.digest.fill(0);
    ++eviction_count_;
  }
  return required_bytes <= capacity_bytes_ - used_bytes_;
}

Status PlasmaObjectPool::Create(const ObjectId& object_id,
                                std::size_t data_size,
                                std::size_t metadata_size,
                                MutableObjectView* view) {
  if (!ValidId(object_id)) {
    return Status::InvalidArgument;
  }
  std::size_t payload_size = 0;
  if (!ValidateSizes(data_size, metadata_size, &payload_size)) {
    return Status::InvalidArgument;
  }

  std::unique_lock<std::mutex> lock(mutex_);
  auto existing_it = objects_.find(object_id);
  if (existing_it != objects_.end()) {
    const ObjectState existing_state = existing_it->second->state;
    if (existing_state == ObjectState::Created ||
        existing_state == ObjectState::Sealed ||
        existing_state == ObjectState::Spilling ||
        existing_state == ObjectState::Spilled) {
      return Status::AlreadyExists;
    }
  }

  if (!EvictOldestLocked(payload_size)) {
    return Status::OutOfMemory;
  }

  auto record = std::make_shared<ObjectRecord>();
  record->id = object_id;
  record->state = ObjectState::Created;
  record->terminal_status = Status::Ok;
  record->storage.assign(payload_size, 0);
  record->data_size = data_size;
  record->metadata_size = metadata_size;
  record->created_at = Clock::now();
  record->last_accessed_at = record->created_at;

  objects_[object_id] = record;
  used_bytes_ += payload_size;

  if (view != nullptr) {
    *view = MutableObjectView(record->storage.data(),
                               record->storage.data() + data_size,
                               data_size, metadata_size);
  }
  return Status::Ok;
}

Status PlasmaObjectPool::Seal(const ObjectId& object_id,
                              Digest* digest_out) {
  if (!ValidId(object_id)) {
    return Status::InvalidArgument;
  }

  std::vector<ReadyNotification> notifications;
  Digest digest{};
  {
    std::unique_lock<std::mutex> lock(mutex_);
    auto object_it = objects_.find(object_id);
    if (object_it == objects_.end()) {
      return Status::NotFound;
    }
    ObjectRecord& record = *object_it->second;
    if (record.state == ObjectState::Sealed) {
      return Status::AlreadySealed;
    }
    if (record.state != ObjectState::Created) {
      return Status::InvalidState;
    }

    Sha256Hasher hasher;
    hasher.Update(record.storage.data(), record.data_size);
    hasher.Update(record.storage.data() + record.data_size,
                  record.metadata_size);
    digest = hasher.Final();
    record.digest = digest;
    record.state = ObjectState::Sealed;
    record.sealed_at = Clock::now();
    record.last_accessed_at = record.sealed_at;
    EnqueueLRUIfUnpinnedLocked(record);

    get_cv_.notify_all();
    notifications =
        NotifyObjectEventLocked(object_id, ObjectState::Sealed, Status::Ok);
    if (digest_out != nullptr) {
      *digest_out = digest;
    }
  }

  for (const ReadyNotification& notification : notifications) {
    notification.callback(notification.result);
  }
  return Status::Ok;
}

Status PlasmaObjectPool::Abort(const ObjectId& object_id) {
  if (!ValidId(object_id)) {
    return Status::InvalidArgument;
  }

  std::vector<ReadyNotification> notifications;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    auto object_it = objects_.find(object_id);
    if (object_it == objects_.end()) {
      return Status::NotFound;
    }
    ObjectRecord& record = *object_it->second;
    if (record.state != ObjectState::Created) {
      return Status::InvalidState;
    }

    const std::size_t freed_bytes = ReleaseStorageLocked(record);
    used_bytes_ -= freed_bytes;
    record.data_size = 0;
    record.metadata_size = 0;
    record.digest.fill(0);
    record.state = ObjectState::Deleted;
    record.terminal_status = Status::Aborted;

    get_cv_.notify_all();
    notifications = NotifyObjectEventLocked(
        object_id, ObjectState::Deleted, Status::Aborted);
  }

  for (const ReadyNotification& notification : notifications) {
    notification.callback(notification.result);
  }
  return Status::Ok;
}

Status PlasmaObjectPool::Delete(const ObjectId& object_id) {
  if (!ValidId(object_id)) {
    return Status::InvalidArgument;
  }

  std::vector<ReadyNotification> notifications;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    auto object_it = objects_.find(object_id);
    if (object_it == objects_.end()) {
      return Status::NotFound;
    }
    ObjectRecord& record = *object_it->second;
    if (record.ref_count > 0) {
      return Status::Pinned;
    }
    if (record.state == ObjectState::Deleted) {
      return Status::Ok;
    }
    if (record.state == ObjectState::Spilling) {
      return Status::InvalidState;
    }

    EraseLRUIfLinkedLocked(record);
    const std::size_t freed_bytes = ReleaseStorageLocked(record);
    used_bytes_ -= freed_bytes;
    record.data_size = 0;
    record.metadata_size = 0;
    record.digest.fill(0);
    record.state = ObjectState::Deleted;
    record.terminal_status = Status::Deleted;

    get_cv_.notify_all();
    notifications = NotifyObjectEventLocked(
        object_id, ObjectState::Deleted, Status::Deleted);
  }

  for (const ReadyNotification& notification : notifications) {
    notification.callback(notification.result);
  }
  return Status::Ok;
}

Status PlasmaObjectPool::PinSealedLocked(const ClientId& client,
                                         const ObjectId& object_id,
                                         ObjectView& view) {
  auto object_it = objects_.find(object_id);
  if (object_it == objects_.end()) {
    return Status::NotFound;
  }
  ObjectRecord& record = *object_it->second;
  if (record.state != ObjectState::Sealed) {
    if (record.state == ObjectState::Created) {
      return Status::InvalidState;
    }
    if (record.state == ObjectState::Evicted) {
      return Status::Evicted;
    }
    if (record.state == ObjectState::Spilled) {
      return Status::Spilled;
    }
    if (record.state == ObjectState::Deleted) {
      return record.terminal_status;
    }
    return Status::InvalidState;
  }

  std::unordered_map<ObjectId, std::size_t>& client_counts =
      client_refs_[client];
  std::size_t& client_count = client_counts[object_id];
  if (client_count == 0 && record.ref_count == 0) {
    EraseLRUIfLinkedLocked(record);
  }
  ++client_count;
  ++record.ref_count;
  record.last_accessed_at = Clock::now();

  view = ObjectView(record.storage.data(),
                    record.storage.data() + record.data_size,
                    record.data_size, record.metadata_size, record.digest);
  return Status::Ok;
}

Status PlasmaObjectPool::TryGet(const ClientId& client,
                                const ObjectId& object_id, ObjectView& view) {
  if (!ValidId(client) || !ValidId(object_id)) {
    return Status::InvalidArgument;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  return PinSealedLocked(client, object_id, view);
}

Status PlasmaObjectPool::Get(const ClientId& client,
                             const ObjectId& object_id, ObjectView& view,
                             std::chrono::milliseconds timeout) {
  if (!ValidId(client) || !ValidId(object_id)) {
    return Status::InvalidArgument;
  }

  std::unique_lock<std::mutex> lock(mutex_);
  auto object_is_available = [&]() {
    auto object_it = objects_.find(object_id);
    return object_it != objects_.end() &&
           object_it->second->state != ObjectState::Created;
  };

  if (timeout.count() < 0) {
    get_cv_.wait(lock, object_is_available);
  } else {
    get_cv_.wait_for(lock, timeout, object_is_available);
  }

  auto object_it = objects_.find(object_id);
  if (object_it == objects_.end() ||
      object_it->second->state == ObjectState::Created) {
    return Status::Timeout;
  }
  return PinSealedLocked(client, object_id, view);
}

Status PlasmaObjectPool::Release(const ClientId& client,
                                 const ObjectId& object_id) {
  if (!ValidId(client) || !ValidId(object_id)) {
    return Status::InvalidArgument;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto client_it = client_refs_.find(client);
  if (client_it == client_refs_.end()) {
    return Status::ClientNotFound;
  }
  auto count_it = client_it->second.find(object_id);
  if (count_it == client_it->second.end() || count_it->second == 0) {
    return Status::RefNotFound;
  }

  std::size_t& client_count = count_it->second;
  --client_count;

  auto object_it = objects_.find(object_id);
  if (object_it != objects_.end()) {
    ObjectRecord& record = *object_it->second;
    if (record.ref_count > 0) {
      --record.ref_count;
    }
    if (record.ref_count == 0) {
      EnqueueLRUIfUnpinnedLocked(record);
    }
  }

  if (client_count == 0) {
    client_it->second.erase(count_it);
  }
  return Status::Ok;
}

void PlasmaObjectPool::FinishWaiterLocked(Waiter& waiter, Status status) {
  if (waiter.finished) {
    return;
  }
  waiter.finished = true;
  waiter.result.status = status;
  waiter.cv.notify_all();
}

void PlasmaObjectPool::EvaluateWaiterLocked(Waiter& waiter) {
  if (waiter.finished) {
    return;
  }

  for (const ObjectId& id : waiter.ids) {
    if (ContainsId(waiter.result.ready_ids, id) ||
        ContainsId(waiter.result.failed_ids, id)) {
      continue;
    }
    auto object_it = objects_.find(id);
    if (object_it == objects_.end()) {
      continue;
    }
    const ObjectRecord& record = *object_it->second;
    if (record.state == ObjectState::Sealed) {
      waiter.result.ready_ids.push_back(id);
    } else if (record.state == ObjectState::Evicted ||
               record.state == ObjectState::Deleted) {
      waiter.result.failed_ids.push_back(id);
    }
  }

  if (waiter.result.ready_ids.size() >= waiter.threshold) {
    FinishWaiterLocked(waiter, Status::Ok);
    return;
  }

  std::size_t possible_ready = waiter.result.ready_ids.size();
  Status failure_status = Status::Ok;
  for (const ObjectId& id : waiter.ids) {
    if (ContainsId(waiter.result.ready_ids, id) ||
        ContainsId(waiter.result.failed_ids, id)) {
      if (ContainsId(waiter.result.failed_ids, id) &&
          failure_status == Status::Ok) {
        auto object_it = objects_.find(id);
        if (object_it != objects_.end()) {
          failure_status = object_it->second->terminal_status;
        }
        if (failure_status == Status::Ok) {
          failure_status = Status::Aborted;
        }
      }
      continue;
    }

    auto object_it = objects_.find(id);
    if (object_it == objects_.end() ||
        object_it->second->state == ObjectState::Created ||
        object_it->second->state == ObjectState::Spilling) {
      ++possible_ready;
    }
  }

  if (possible_ready < waiter.threshold) {
    FinishWaiterLocked(waiter, failure_status != Status::Ok
                                     ? failure_status
                                     : Status::Aborted);
  }
}

std::vector<ReadyNotification> PlasmaObjectPool::NotifyObjectEventLocked(
    const ObjectId& object_id, ObjectState state, Status terminal_status) {
  std::vector<ReadyNotification> notifications;
  for (auto waiter_it = waiters_.begin(); waiter_it != waiters_.end();) {
    Waiter& waiter = *waiter_it->second;
    if (!ContainsId(waiter.ids, object_id)) {
      ++waiter_it;
      continue;
    }

    if (state == ObjectState::Sealed) {
      if (!ContainsId(waiter.result.ready_ids, object_id)) {
        waiter.result.ready_ids.push_back(object_id);
      }
    } else if (!ContainsId(waiter.result.failed_ids, object_id)) {
      waiter.result.failed_ids.push_back(object_id);
      if (terminal_status != Status::Ok) {
        // The record already stores the precise terminal status; this
        // parameter is retained for call-site clarity.
      }
    }

    EvaluateWaiterLocked(waiter);
    if (!waiter.finished) {
      ++waiter_it;
      continue;
    }

    waiter.cv.notify_all();
    if (waiter.callback) {
      ReadyNotification notification;
      notification.callback = std::move(waiter.callback);
      notification.result = waiter.result;
      notifications.push_back(std::move(notification));
    }
    waiter_it = waiters_.erase(waiter_it);
  }
  return notifications;
}

Status PlasmaObjectPool::Wait(const std::vector<ObjectId>& object_ids,
                               std::size_t num_ready,
                               std::chrono::milliseconds timeout,
                               WaitResult& result) {
  result = WaitResult{};
  std::vector<ObjectId> ids;
  ids.reserve(object_ids.size());
  for (const ObjectId& id : object_ids) {
    if (!ValidId(id)) {
      return Status::InvalidArgument;
    }
    if (!ContainsId(ids, id)) {
      ids.push_back(id);
    }
  }
  if (ids.empty() || num_ready == 0 || num_ready > ids.size()) {
    return Status::InvalidArgument;
  }

  std::shared_ptr<Waiter> waiter = std::make_shared<Waiter>();
  waiter->ids = std::move(ids);
  waiter->threshold = num_ready;

  std::unique_lock<std::mutex> lock(mutex_);
  waiter->token = next_subscription_id_++;
  EvaluateWaiterLocked(*waiter);
  if (waiter->finished) {
    result = waiter->result;
    return result.status;
  }

  waiters_.emplace(waiter->token, waiter);
  if (timeout.count() < 0) {
    waiter->cv.wait(lock, [&]() { return waiter->finished; });
  } else {
    const Clock::time_point deadline = Clock::now() + timeout;
    waiter->cv.wait_until(lock, deadline,
                          [&]() { return waiter->finished; });
  }

  if (waiter->finished) {
    result = waiter->result;
    return result.status;
  }

  waiters_.erase(waiter->token);
  result.status = Status::Timeout;
  result.ready_ids = waiter->result.ready_ids;
  return Status::Timeout;
}

SubscriptionId PlasmaObjectPool::Subscribe(
    const std::vector<ObjectId>& object_ids, std::size_t num_ready,
    ReadyCallback callback) {
  if (!callback) {
    return kInvalidSubscription;
  }
  std::vector<ObjectId> ids;
  ids.reserve(object_ids.size());
  for (const ObjectId& id : object_ids) {
    if (!ValidId(id) || !ContainsId(ids, id)) {
      if (!ValidId(id)) {
        return kInvalidSubscription;
      }
      ids.push_back(id);
    }
  }
  if (ids.empty() || num_ready == 0 || num_ready > ids.size()) {
    return kInvalidSubscription;
  }

  auto waiter = std::make_shared<Waiter>();
  waiter->token = next_subscription_id_++;
  waiter->ids = std::move(ids);
  waiter->threshold = num_ready;
  waiter->callback = std::move(callback);

  WaitResult immediate_result;
  ReadyCallback immediate_callback;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    EvaluateWaiterLocked(*waiter);
    if (waiter->finished) {
      immediate_result = waiter->result;
      immediate_callback = std::move(waiter->callback);
    } else {
      waiters_.emplace(waiter->token, waiter);
    }
  }

  if (immediate_callback) {
    immediate_callback(immediate_result);
  }
  return waiter->token;
}

SubscriptionId PlasmaObjectPool::SubscribeObject(const ObjectId& object_id,
                                                 ReadyCallback callback) {
  return Subscribe(std::vector<ObjectId>{std::move(object_id)}, 1,
                   std::move(callback));
}

bool PlasmaObjectPool::Unsubscribe(SubscriptionId subscription_id) {
  if (subscription_id == kInvalidSubscription) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto waiter_it = waiters_.find(subscription_id);
  if (waiter_it == waiters_.end()) {
    return false;
  }
  waiters_.erase(waiter_it);
  return true;
}

Status PlasmaObjectPool::SetSpillHook(SpillHook hook) {
  std::lock_guard<std::mutex> lock(mutex_);
  spill_hook_ = std::move(hook);
  return Status::Ok;
}

Status PlasmaObjectPool::RequestSpill(const ObjectId& object_id) {
  if (!ValidId(object_id)) {
    return Status::InvalidArgument;
  }

  SpillHook hook;
  SpillDescriptor descriptor{};
  {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!spill_hook_) {
      return Status::SpillHookMissing;
    }
    auto object_it = objects_.find(object_id);
    if (object_it == objects_.end()) {
      return Status::NotFound;
    }
    ObjectRecord& record = *object_it->second;
    if (record.state != ObjectState::Sealed) {
      return Status::InvalidState;
    }
    if (record.ref_count != 0) {
      return Status::Pinned;
    }
    if (!record.lru_linked) {
      return Status::InvalidState;
    }

    EraseLRUIfLinkedLocked(record);
    record.state = ObjectState::Spilling;
    hook = spill_hook_;
    descriptor.id = record.id;
    descriptor.state = record.state;
    descriptor.data_size = record.data_size;
    descriptor.metadata_size = record.metadata_size;
    descriptor.data = record.storage.data();
    descriptor.metadata = record.storage.data() + record.data_size;
    descriptor.digest = record.digest;
  }

  const bool accepted = hook(descriptor);
  if (!accepted) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto object_it = objects_.find(object_id);
    if (object_it != objects_.end()) {
      ObjectRecord& record = *object_it->second;
      if (record.state == ObjectState::Spilling) {
        record.state = ObjectState::Sealed;
        EnqueueLRUIfUnpinnedLocked(record);
      }
    }
    return Status::SpillRejected;
  }
  return Status::Ok;
}

Status PlasmaObjectPool::RequestColdestSpill(ObjectId* selected_id) {
  ObjectId selected;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lru_.empty()) {
      return Status::NotFound;
    }
    selected = lru_.front();
  }
  if (selected_id != nullptr) {
    *selected_id = selected;
  }
  return RequestSpill(selected);
}

Status PlasmaObjectPool::CompleteSpill(const ObjectId& object_id) {
  if (!ValidId(object_id)) {
    return Status::InvalidArgument;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto object_it = objects_.find(object_id);
  if (object_it == objects_.end()) {
    return Status::NotFound;
  }
  ObjectRecord& record = *object_it->second;
  if (record.state != ObjectState::Spilling) {
    return Status::InvalidState;
  }

  record.state = ObjectState::Spilled;
  record.terminal_status = Status::Ok;
  if (record.ref_count == 0) {
    const std::size_t freed_bytes = ReleaseStorageLocked(record);
    used_bytes_ -= freed_bytes;
  }
  ++spilled_count_;
  return Status::Ok;
}

Status PlasmaObjectPool::FailSpill(const ObjectId& object_id) {
  if (!ValidId(object_id)) {
    return Status::InvalidArgument;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto object_it = objects_.find(object_id);
  if (object_it == objects_.end()) {
    return Status::NotFound;
  }
  ObjectRecord& record = *object_it->second;
  if (record.state != ObjectState::Spilling) {
    return Status::InvalidState;
  }
  record.state = ObjectState::Sealed;
  EnqueueLRUIfUnpinnedLocked(record);
  return Status::Ok;
}

Status PlasmaObjectPool::GetInfo(const ObjectId& object_id,
                                 ObjectInfo& info) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto object_it = objects_.find(object_id);
  if (object_it == objects_.end()) {
    return Status::NotFound;
  }
  const ObjectRecord& record = *object_it->second;
  info.id = record.id;
  info.state = record.state;
  info.data_size = record.data_size;
  info.metadata_size = record.metadata_size;
  info.payload_bytes = record.data_size + record.metadata_size;
  info.ref_count = record.ref_count;
  info.pinned = record.ref_count > 0;
  info.digest = record.digest;
  info.created_at = record.created_at;
  info.sealed_at = record.sealed_at;
  info.last_accessed_at = record.last_accessed_at;
  return Status::Ok;
}

std::vector<ObjectId> PlasmaObjectPool::ListObjects() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<ObjectId> ids;
  ids.reserve(objects_.size());
  for (const auto& entry : objects_) {
    ids.push_back(entry.first);
  }
  return ids;
}

std::vector<ObjectId> PlasmaObjectPool::LRUOrder() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return std::vector<ObjectId>(lru_.begin(), lru_.end());
}

std::size_t PlasmaObjectPool::CapacityBytes() const noexcept {
  return capacity_bytes_;
}

std::size_t PlasmaObjectPool::UsedBytes() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return used_bytes_;
}

std::size_t PlasmaObjectPool::ObjectRefCount(const ObjectId& object_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto object_it = objects_.find(object_id);
  return object_it == objects_.end() ? 0 : object_it->second->ref_count;
}

std::size_t PlasmaObjectPool::ClientRefCount(const ClientId& client,
                                             const ObjectId& object_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto client_it = client_refs_.find(client);
  if (client_it == client_refs_.end()) {
    return 0;
  }
  auto count_it = client_it->second.find(object_id);
  return count_it == client_it->second.end() ? 0 : count_it->second;
}

std::size_t PlasmaObjectPool::ClientTotalRefs(const ClientId& client) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto client_it = client_refs_.find(client);
  if (client_it == client_refs_.end()) {
    return 0;
  }
  std::size_t total = 0;
  for (const auto& reference : client_it->second) {
    total += reference.second;
  }
  return total;
}

std::size_t PlasmaObjectPool::EvictionCount() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return eviction_count_;
}

std::size_t PlasmaObjectPool::SpilledCount() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return spilled_count_;
}

}  // namespace plasma_pool
