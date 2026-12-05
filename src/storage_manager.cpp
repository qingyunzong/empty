#include "gsb/storage_manager.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gsb::storage {

const char* state_name(ShardState state) {
  switch (state) {
    case ShardState::OnNvme: return "ON_NVME";
    case ShardState::Prefetching: return "PREFETCHING";
    case ShardState::InPinned: return "IN_PINNED";
    case ShardState::OnDevice: return "ON_DEVICE";
    case ShardState::Evicting: return "EVICTING";
  }
  return "UNKNOWN";
}

const char* io_op_name(IoOp op) {
  return op == IoOp::Read ? "READ" : "WRITE";
}

const char* status_name(Status status) {
  switch (status) {
    case Status::Ok: return "OK";
    case Status::InvalidArgument: return "INVALID_ARGUMENT";
    case Status::NotFound: return "NOT_FOUND";
    case Status::Busy: return "BUSY";
    case Status::BudgetExhausted: return "BUDGET_EXHAUSTED";
    case Status::IoError: return "IO_ERROR";
    case Status::Cancelled: return "CANCELLED";
    case Status::Shutdown: return "SHUTDOWN";
    case Status::InternalError: return "INTERNAL_ERROR";
  }
  return "UNKNOWN";
}

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint64_t kInvalidShard = std::numeric_limits<std::uint64_t>::max();

std::string make_path(const StorageConfig& config, std::uint64_t id) {
  return config.nvme_dir + "/shard_" + std::to_string(id) + ".bin";
}

struct IoJob {
  std::uint64_t job_id = 0;
  std::uint64_t shard_id = 0;
  IoOp op = IoOp::Read;
  std::size_t bytes = 0;
  std::shared_ptr<std::vector<std::uint8_t>> buffer;
  std::string path;
  std::atomic<JobPhase> phase{JobPhase::Queued};
  std::atomic<bool> cancel_requested{false};
  Clock::time_point enqueued_at;
  Clock::time_point started_at;
  Clock::time_point finished_at;
};

struct Slot {
  int index = -1;
  bool occupied = false;
  std::uint64_t shard_id = kInvalidShard;
  std::shared_ptr<std::vector<std::uint8_t>> storage;
};

struct Shard {
  std::uint64_t id = 0;
  std::size_t bytes = 0;
  ShardState state = ShardState::OnNvme;
  std::int64_t pins = 0;
  bool dirty = false;
  std::uint64_t version = 0;
  int slot = -1;
  std::shared_ptr<std::vector<std::uint8_t>> pinned;
  std::shared_ptr<std::vector<std::uint8_t>> device;
  std::shared_ptr<IoJob> io;
  std::uint64_t last_used = 0;
  std::uint64_t read_count = 0;
  std::uint64_t write_count = 0;
  std::string last_error;
};

struct AcquireOutcome {
  Status status = Status::Ok;
  std::string message;
  std::size_t bytes = 0;
};

}  // namespace

struct StorageManager::Impl {
  explicit Impl(StorageConfig config) : cfg_(std::move(config)) {
    if (cfg_.pinned_pool_slots == 0) {
      cfg_.pinned_pool_slots = 1;
    }
    slot_capacity_ = cfg_.pinned_slot_bytes;
    slots_.resize(cfg_.pinned_pool_slots);
    for (std::size_t i = 0; i < slots_.size(); ++i) {
      slots_[i].index = static_cast<int>(i);
    }
    std::error_code ec;
    std::filesystem::create_directories(cfg_.nvme_dir, ec);
    if (ec) {
      throw std::runtime_error("cannot create NVMe directory '" + cfg_.nvme_dir +
                               "': " + ec.message());
    }
  }

  ~Impl() {
    shutdown();
  }

  void start_workers() {
    const unsigned count = cfg_.io_threads == 0 ? 1u : cfg_.io_threads;
    workers_.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
      workers_.emplace_back([this] { worker_loop(); });
    }
  }

  std::string path_for(std::uint64_t id) const {
    return make_path(cfg_, id);
  }

  // -----------------------------------------------------------------------
  // Registration / seeding
  // -----------------------------------------------------------------------

  Status register_shard(std::uint64_t id, std::size_t bytes) {
    if (bytes == 0) {
      return Status::InvalidArgument;
    }
    if (bytes > cfg_.device_budget_bytes) {
      return Status::BudgetExhausted;
    }
    std::lock_guard<std::mutex> lock(mtx_);
    if (closed_) {
      return Status::Shutdown;
    }
    if (shards_.find(id) != shards_.end()) {
      return Status::InvalidArgument;
    }
    if (cfg_.pinned_slot_bytes != 0 && bytes > cfg_.pinned_slot_bytes) {
      return Status::BudgetExhausted;
    }
    if (cfg_.pinned_slot_bytes == 0) {
      slot_capacity_ = std::max(slot_capacity_, bytes);
    }
    auto shard = std::make_unique<Shard>();
    shard->id = id;
    shard->bytes = bytes;
    const std::string path = path_for(id);
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      if (!out) {
        return Status::IoError;
      }
      const std::vector<char> zeros(bytes, static_cast<char>(0));
      out.write(zeros.data(), static_cast<std::streamsize>(bytes));
      out.flush();
      if (!out) {
        return Status::IoError;
      }
    }
    shards_.emplace(id, std::move(shard));
    return Status::Ok;
  }

  Status seed_shard(std::uint64_t id, const std::vector<std::uint8_t>& data) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (closed_) {
      return Status::Shutdown;
    }
    auto it = shards_.find(id);
    if (it == shards_.end()) {
      return Status::NotFound;
    }
    Shard& shard = *it->second;
    if (data.size() != shard.bytes) {
      return Status::InvalidArgument;
    }
    if (shard.state != ShardState::OnNvme || shard.io) {
      return Status::Busy;
    }
    std::ofstream out(path_for(id), std::ios::binary | std::ios::trunc);
    if (!out) {
      return Status::IoError;
    }
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
    out.flush();
    if (!out) {
      return Status::IoError;
    }
    return Status::Ok;
  }

  Status register_with_fill(std::uint64_t id, std::size_t bytes,
                            std::uint8_t fill) {
    Status status = register_shard(id, bytes);
    if (status != Status::Ok) {
      return status;
    }
    const std::vector<std::uint8_t> pattern(bytes, fill);
    return seed_shard(id, pattern);
  }

  // -----------------------------------------------------------------------
  // Slot / budget accounting (caller holds mtx_)
  // -----------------------------------------------------------------------

  bool slot_alloc_possible_locked() const {
    for (const Slot& slot : slots_) {
      if (!slot.occupied) {
        return true;
      }
    }
    for (const auto& entry : shards_) {
      const Shard& shard = *entry.second;
      if (shard.state == ShardState::InPinned && shard.pins == 0 &&
          !shard.dirty && shard.slot >= 0) {
        return true;
      }
    }
    return false;
  }

  void release_slot_locked(Shard& shard) {
    if (shard.slot >= 0) {
      Slot& slot = slots_[static_cast<std::size_t>(shard.slot)];
      slot.occupied = false;
      slot.shard_id = kInvalidShard;
      --pinned_used_;
      shard.slot = -1;
    }
    shard.pinned.reset();
  }

  void drop_pinned_locked(Shard& shard) {
    release_slot_locked(shard);
    shard.state = ShardState::OnNvme;
  }

  int alloc_slot_locked(Shard& shard) {
    for (std::size_t i = 0; i < slots_.size(); ++i) {
      Slot& slot = slots_[i];
      if (slot.occupied) {
        continue;
      }
      if (!slot.storage || slot.storage->size() < shard.bytes) {
        slot.storage = std::make_shared<std::vector<std::uint8_t>>(slot_capacity_);
      }
      slot.occupied = true;
      slot.shard_id = shard.id;
      ++pinned_used_;
      stats_.peak_pinned_slots =
          std::max(stats_.peak_pinned_slots, static_cast<std::uint64_t>(pinned_used_));
      shard.slot = slot.index;
      shard.pinned = slot.storage;
      return slot.index;
    }

    Shard* victim = nullptr;
    for (auto& entry : shards_) {
      Shard& candidate = *entry.second;
      if (candidate.state == ShardState::InPinned && candidate.pins == 0 &&
          !candidate.dirty && candidate.slot >= 0) {
        if (victim == nullptr || candidate.last_used < victim->last_used) {
          victim = &candidate;
        }
      }
    }
    if (victim != nullptr) {
      drop_pinned_locked(*victim);
      return alloc_slot_locked(shard);
    }
    return -1;
  }

  void add_device_bytes_locked(Shard& shard) {
    shard.device = std::make_shared<std::vector<std::uint8_t>>(shard.bytes);
    device_used_ += shard.bytes;
    stats_.peak_device_bytes =
        std::max(stats_.peak_device_bytes, static_cast<std::uint64_t>(device_used_));
  }

  void free_device_bytes_locked(Shard& shard) {
    if (shard.device) {
      device_used_ -= shard.bytes;
      shard.device.reset();
    }
  }

  // Move a pinned slot buffer into the device tier, breaking the alias with
  // the pool slot so the slot can be reused safely.
  void transfer_pinned_to_device_locked(Shard& shard) {
    auto buffer = shard.pinned;
    shard.pinned.reset();
    if (shard.slot >= 0) {
      Slot& slot = slots_[static_cast<std::size_t>(shard.slot)];
      slot.occupied = false;
      slot.shard_id = kInvalidShard;
      slot.storage.reset();
      --pinned_used_;
      shard.slot = -1;
    }
    shard.device = std::move(buffer);
    device_used_ += shard.bytes;
    stats_.peak_device_bytes =
        std::max(stats_.peak_device_bytes, static_cast<std::uint64_t>(device_used_));
  }

  // -----------------------------------------------------------------------
  // Job enqueue / completion
  // -----------------------------------------------------------------------

  void enqueue_locked(const std::shared_ptr<IoJob>& job) {
    queue_.push_back(job);
    ++active_jobs_;
    cv_.notify_all();
  }

  void launch_read_locked(Shard& shard) {
    auto job = std::make_shared<IoJob>();
    job->job_id = ++job_seq_;
    job->shard_id = shard.id;
    job->op = IoOp::Read;
    job->bytes = shard.bytes;
    job->buffer = shard.pinned;
    job->path = path_for(shard.id);
    job->enqueued_at = Clock::now();
    shard.state = ShardState::Prefetching;
    shard.io = job;
    enqueue_locked(job);
  }

  void terminate_locked(const std::shared_ptr<IoJob>& job, JobPhase result,
                       const std::string& error) {
    const JobPhase current = job->phase.load();
    if (current == JobPhase::Done || current == JobPhase::Failed ||
        current == JobPhase::Cancelled) {
      return;
    }
    job->phase.store(result);
    job->finished_at = Clock::now();
    --active_jobs_;

    traces_.push_back(JobTrace{job->job_id, job->shard_id, job->op, result,
                               job->started_at, job->finished_at});
    if (result == JobPhase::Failed) {
      ++stats_.failed_jobs;
      bg_errors_.push_back("shard " + std::to_string(job->shard_id) + " " +
                           io_op_name(job->op) + " failed: " + error);
    } else if (result == JobPhase::Cancelled) {
      ++stats_.cancelled_jobs;
    } else if (result == JobPhase::Done) {
      if (job->op == IoOp::Read) {
        stats_.read_bytes += static_cast<std::uint64_t>(job->bytes);
      } else {
        stats_.write_bytes += static_cast<std::uint64_t>(job->bytes);
      }
    }

    auto it = shards_.find(job->shard_id);
    if (it != shards_.end()) {
      apply_terminal_to_shard_locked(*it->second, job, result, error);
    }
    enforce_invariants_locked();
  }

  void apply_terminal_to_shard_locked(Shard& shard,
                                      const std::shared_ptr<IoJob>& job,
                                      JobPhase result, const std::string& error) {
    // A RAW handoff may already have detached the shard from this job.
    if (shard.io.get() != job.get()) {
      return;
    }
    shard.io.reset();

    if (job->op == IoOp::Read) {
      if (result == JobPhase::Done) {
        shard.state = ShardState::InPinned;
        shard.last_error.clear();
        return;
      }
      // Failed or cancelled speculative read: release the reserved slot and
      // return to the durable baseline so the next acquire can retry.
      release_slot_locked(shard);
      shard.state = ShardState::OnNvme;
      if (result == JobPhase::Failed) {
        shard.last_error = error;
      }
      return;
    }

    // Write job terminal.
    if (result == JobPhase::Done) {
      release_slot_locked(shard);
      shard.state = ShardState::OnNvme;
      shard.dirty = false;
      shard.last_error.clear();
      return;
    }

    // Write failed or was cancelled before completion: the slot buffer still
    // holds the authoritative dirty bytes.  Recover them into the device tier
    // when budget allows; otherwise keep the dirty copy in the pinned slot.
    shard.last_error = error;
    if (device_used_ + shard.bytes <= cfg_.device_budget_bytes) {
      transfer_pinned_to_device_locked(shard);
      shard.state = ShardState::OnDevice;
    } else {
      shard.state = ShardState::InPinned;
    }
    shard.dirty = true;
  }

  // -----------------------------------------------------------------------
  // Eviction / promotion / RAW
  // -----------------------------------------------------------------------

  Shard* pick_device_victim_locked(const Shard* requester) const {
    Shard* victim = nullptr;
    for (const auto& entry : shards_) {
      Shard& candidate = *entry.second;
      if (candidate.state != ShardState::OnDevice || candidate.pins != 0) {
        continue;
      }
      if (requester != nullptr && candidate.id == requester->id) {
        continue;
      }
      if (victim == nullptr || candidate.last_used < victim->last_used) {
        victim = &candidate;
      }
    }
    return victim;
  }

  Status begin_evict_locked(Shard& shard, std::unique_lock<std::mutex>& lock) {
    if (shard.state != ShardState::OnDevice || shard.pins != 0) {
      return Status::Busy;
    }

    if (!shard.dirty) {
      free_device_bytes_locked(shard);
      shard.state = ShardState::OnNvme;
      ++stats_.device_evictions;
      ++stats_.clean_drops;
      enforce_invariants_locked();
      return Status::Ok;
    }

    while (alloc_slot_locked(shard) < 0) {
      cv_.wait(lock, [this] { return closed_ || slot_alloc_possible_locked(); });
      if (closed_) {
        return Status::Shutdown;
      }
    }
    // alloc_slot_locked() assigned shard.pinned to the slot storage.
    std::memcpy(shard.pinned->data(), shard.device->data(), shard.bytes);

    auto job = std::make_shared<IoJob>();
    job->job_id = ++job_seq_;
    job->shard_id = shard.id;
    job->op = IoOp::Write;
    job->bytes = shard.bytes;
    job->buffer = shard.pinned;
    job->path = path_for(shard.id);
    job->enqueued_at = Clock::now();

    shard.state = ShardState::Evicting;
    shard.io = job;
    free_device_bytes_locked(shard);
    ++stats_.device_evictions;
    ++stats_.dirty_writebacks;
    enqueue_locked(job);
    enforce_invariants_locked();
    return Status::Ok;
  }

  Status ensure_device_room_locked(std::size_t need,
                                   std::unique_lock<std::mutex>& lock,
                                   const Shard* requester) {
    while (device_used_ + need > cfg_.device_budget_bytes) {
      Shard* victim = pick_device_victim_locked(requester);
      if (victim == nullptr) {
        return Status::BudgetExhausted;
      }
      Status status = begin_evict_locked(*victim, lock);
      if (status != Status::Ok) {
        return status;
      }
    }
    return Status::Ok;
  }

  Status promote_locked(Shard& shard, std::unique_lock<std::mutex>& lock) {
    Status room = ensure_device_room_locked(shard.bytes, lock, &shard);
    if (room != Status::Ok) {
      return room;
    }
    if (!shard.pinned) {
      return Status::InternalError;
    }
    add_device_bytes_locked(shard);
    std::memcpy(shard.device->data(), shard.pinned->data(), shard.bytes);
    release_slot_locked(shard);
    shard.state = ShardState::OnDevice;
    shard.last_used = ++clock_;
    ++stats_.pinned_promotions;
    enforce_invariants_locked();
    return Status::Ok;
  }

  // Direct in-memory handoff for a write job that is still sitting in the
  // executor queue.  The queue removal happens under mtx_, so no worker can
  // touch the buffer concurrently.
  Status handoff_queued_write_locked(Shard& shard,
                                     const std::shared_ptr<IoJob>& job) {
    bool removed_from_queue = false;
    for (auto it = queue_.begin(); it != queue_.end(); ++it) {
      if (it->get() == job.get()) {
        queue_.erase(it);
        removed_from_queue = true;
        break;
      }
    }
    if (!removed_from_queue) {
      // Defensive: phase said Queued but the job was not found.  Fall back to
      // the durable barrier by reporting Busy to the caller logic.
      return Status::Busy;
    }

    transfer_pinned_to_device_locked(shard);
    shard.state = ShardState::OnDevice;
    shard.dirty = true;
    shard.io.reset();
    ++stats_.raw_handoffs;

    terminate_locked(job, JobPhase::Cancelled,
                      "RAW handoff: queued write superseded by fresh acquire");
    enforce_invariants_locked();
    return Status::Ok;
  }

  Status handle_raw_locked(Shard& shard, std::unique_lock<std::mutex>& lock) {
    const std::shared_ptr<IoJob> job = shard.io;
    if (!job || job->op != IoOp::Write) {
      cv_.wait(lock, [&] { return closed_ || shard.state != ShardState::Evicting; });
      return closed_ ? Status::Shutdown : Status::Ok;
    }

    const bool still_queued = job->phase.load() == JobPhase::Queued;
    if (cfg_.raw_mode == RawMode::HandoffQueued && still_queued &&
        device_used_ + shard.bytes <= cfg_.device_budget_bytes) {
      Status handoff = handoff_queued_write_locked(shard, job);
      if (handoff == Status::Ok) {
        return Status::Ok;
      }
      // Fall through to the wait barrier if the handoff could not proceed.
    }

    ++stats_.raw_barrier_waits;
    cv_.wait(lock, [&] { return closed_ || shard.state != ShardState::Evicting; });
    return closed_ ? Status::Shutdown : Status::Ok;
  }

  // -----------------------------------------------------------------------
  // Public operations (impl side)
  // -----------------------------------------------------------------------

  Status prefetch(std::uint64_t id) {
    std::unique_lock<std::mutex> lock(mtx_);
    if (closed_) {
      return Status::Shutdown;
    }
    auto it = shards_.find(id);
    if (it == shards_.end()) {
      return Status::NotFound;
    }
    Shard& shard = *it->second;
    ++stats_.prefetch_intents;

    if (shard.state == ShardState::OnNvme && !shard.io) {
      while (alloc_slot_locked(shard) < 0) {
        cv_.wait(lock, [this] { return closed_ || slot_alloc_possible_locked(); });
        if (closed_) {
          return Status::Shutdown;
        }
      }
      launch_read_locked(shard);
      return Status::Ok;
    }
    ++stats_.dedup_reuses;
    return Status::Ok;
  }

  std::size_t lookahead(const std::vector<std::uint64_t>& sequence,
                        std::size_t current_index) {
    std::unique_lock<std::mutex> lock(mtx_);
    if (closed_) {
      return 0;
    }
    std::size_t launched = 0;
    for (std::size_t offset = 1; offset <= cfg_.lookahead_k; ++offset) {
      const std::size_t index = current_index + offset;
      if (index >= sequence.size()) {
        break;
      }
      const std::uint64_t id = sequence[index];
      auto it = shards_.find(id);
      if (it == shards_.end()) {
        continue;
      }
      Shard& shard = *it->second;
      ++stats_.prefetch_intents;
      if (shard.state == ShardState::OnNvme && !shard.io) {
        while (alloc_slot_locked(shard) < 0) {
          cv_.wait(lock, [this] { return closed_ || slot_alloc_possible_locked(); });
          if (closed_) {
            return launched;
          }
        }
        launch_read_locked(shard);
        ++launched;
      } else {
        ++stats_.dedup_reuses;
      }
    }
    return launched;
  }

  AcquireOutcome acquire(std::uint64_t id) {
    std::unique_lock<std::mutex> lock(mtx_);
    if (closed_) {
      return {Status::Shutdown, "storage manager is shut down", 0};
    }
    auto it = shards_.find(id);
    if (it == shards_.end()) {
      return {Status::NotFound, "unknown shard id " + std::to_string(id), 0};
    }
    Shard& shard = *it->second;
    ++shard.pins;

    int read_attempts = 0;
    for (;;) {
      if (closed_) {
        --shard.pins;
        return {Status::Shutdown, "storage manager is shut down", shard.bytes};
      }

      switch (shard.state) {
        case ShardState::OnDevice:
          ++stats_.device_hits;
          shard.last_used = ++clock_;
          return {Status::Ok, {}, shard.bytes};

        case ShardState::InPinned: {
          Status status = promote_locked(shard, lock);
          if (status != Status::Ok) {
            --shard.pins;
            return {status, status_name(status), shard.bytes};
          }
          return {Status::Ok, {}, shard.bytes};
        }

        case ShardState::Prefetching:
          cv_.wait(lock, [&] {
            return closed_ || shard.state != ShardState::Prefetching;
          });
          if (shard.state == ShardState::OnNvme && !shard.last_error.empty()) {
            // The waited read failed; the loop re-issues it with a bounded
            // number of retries below via the OnNvme branch.
          }
          break;

        case ShardState::Evicting: {
          Status status = handle_raw_locked(shard, lock);
          if (status != Status::Ok) {
            --shard.pins;
            return {status, status_name(status), shard.bytes};
          }
          break;
        }

        case ShardState::OnNvme: {
          ++read_attempts;
          if (read_attempts > kMaxReadAttempts) {
            --shard.pins;
            return {Status::IoError,
                    "repeated prefetch failures for shard " + std::to_string(id) +
                        ": " + shard.last_error,
                    shard.bytes};
          }
          while (alloc_slot_locked(shard) < 0) {
            cv_.wait(lock, [this] { return closed_ || slot_alloc_possible_locked(); });
            if (closed_) {
              --shard.pins;
              return {Status::Shutdown, "storage manager is shut down", shard.bytes};
            }
          }
          launch_read_locked(shard);
          cv_.wait(lock, [&] {
            return closed_ || shard.state != ShardState::Prefetching;
          });
          break;
        }
      }
    }
  }

  Status evict(std::uint64_t id) {
    std::unique_lock<std::mutex> lock(mtx_);
    if (closed_) {
      return Status::Shutdown;
    }
    auto it = shards_.find(id);
    if (it == shards_.end()) {
      return Status::NotFound;
    }
    Shard& shard = *it->second;
    if (shard.pins != 0) {
      return Status::Busy;
    }
    if (shard.state != ShardState::OnDevice) {
      return Status::InvalidArgument;
    }
    return begin_evict_locked(shard, lock);
  }

  Status flush_dirty() {
    {
      std::unique_lock<std::mutex> lock(mtx_);
      if (closed_) {
        return Status::Shutdown;
      }
      for (auto& entry : shards_) {
        Shard& shard = *entry.second;
        if (shard.state == ShardState::OnDevice && shard.dirty &&
            shard.pins == 0) {
          Status status = begin_evict_locked(shard, lock);
          if (status != Status::Ok) {
            return status;
          }
        }
      }
    }
    return drain();
  }

  Status drain() {
    std::unique_lock<std::mutex> lock(mtx_);
    cv_.wait(lock, [this] { return queue_.empty() && active_jobs_ == 0; });
    return bg_errors_.empty() ? Status::Ok : Status::IoError;
  }

  std::size_t cancel_pending_prefetches() {
    std::lock_guard<std::mutex> lock(mtx_);
    std::size_t removed = 0;
    for (auto it = queue_.begin(); it != queue_.end();) {
      std::shared_ptr<IoJob> job = *it;
      if (job->op == IoOp::Read &&
          job->phase.load() == JobPhase::Queued) {
        it = queue_.erase(it);
        terminate_locked(job, JobPhase::Cancelled, "prefetch cancelled");
        ++removed;
      } else {
        ++it;
      }
    }
    // A worker may have popped a read and be parked at the pause gate before
    // starting it; mark it for cancellation so the worker settles it.
    for (auto& entry : shards_) {
      Shard& shard = *entry.second;
      if (shard.io && shard.io->op == IoOp::Read &&
          shard.io->phase.load() == JobPhase::Dequeued) {
        shard.io->cancel_requested.store(true);
      }
    }
    cv_.notify_all();
    return removed;
  }

  void pause_io() {
    std::lock_guard<std::mutex> lock(mtx_);
    paused_ = true;
    cv_.notify_all();
  }

  void resume_io() {
    std::lock_guard<std::mutex> lock(mtx_);
    paused_ = false;
    cv_.notify_all();
  }

  bool io_paused() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return paused_;
  }

  void shutdown() {
    {
      std::lock_guard<std::mutex> lock(mtx_);
      if (closed_) {
        return;
      }
      closed_ = true;
      paused_ = false;
      cv_.notify_all();
    }
    // Safe drain: let every queued/running job (including durability writes)
    // finish before stopping workers.
    drain();
    {
      std::lock_guard<std::mutex> lock(mtx_);
      workers_stop_ = true;
      cv_.notify_all();
    }
    for (std::thread& worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
  }

  // -----------------------------------------------------------------------
  // Observability
  // -----------------------------------------------------------------------

  Stats stats_snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return stats_;
  }

  Snapshot snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    Snapshot result;
    result.device_used_bytes = device_used_;
    result.device_budget_bytes = cfg_.device_budget_bytes;
    result.pinned_used_slots = pinned_used_;
    result.pinned_pool_slots = cfg_.pinned_pool_slots;
    result.shards.reserve(shards_.size());
    for (const auto& entry : shards_) {
      const Shard& shard = *entry.second;
      ShardInfo info;
      info.id = shard.id;
      info.bytes = shard.bytes;
      info.state = shard.state;
      info.pin_count = shard.pins;
      info.dirty = shard.dirty;
      info.pinned_slot = shard.slot;
      info.active_job = shard.io ? shard.io->phase.load() : JobPhase::Queued;
      info.version = shard.version;
      info.read_io_count = shard.read_count;
      info.write_io_count = shard.write_count;
      info.last_error = shard.last_error;
      result.shards.push_back(info);
    }
    return result;
  }

  std::vector<JobTrace> traces() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return traces_;
  }

  std::vector<std::string> take_errors() {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<std::string> errors;
    errors.swap(bg_errors_);
    return errors;
  }

  std::string invariant_report_locked() const {
    std::ostringstream out;
    bool healthy = true;
    if (device_used_ > cfg_.device_budget_bytes) {
      healthy = false;
      out << "device budget exceeded: used=" << device_used_
          << " budget=" << cfg_.device_budget_bytes << ';';
    }
    if (pinned_used_ > cfg_.pinned_pool_slots) {
      healthy = false;
      out << "pinned slots exceeded: used=" << pinned_used_
          << " slots=" << cfg_.pinned_pool_slots << ';';
    }

    std::size_t device_bytes_sum = 0;
    for (const auto& entry : shards_) {
      const Shard& shard = *entry.second;
      if (shard.bytes > cfg_.device_budget_bytes) {
        healthy = false;
        out << "shard " << shard.id << " larger than device budget;";
      }
      switch (shard.state) {
        case ShardState::OnNvme:
          if (shard.device || shard.pinned || shard.slot != -1 || shard.io) {
            healthy = false;
            out << "shard " << shard.id << " ON_NVME has memory/io residency;";
          }
          break;
        case ShardState::Prefetching:
          if (shard.slot < 0 || !shard.pinned || !shard.io ||
              shard.io->op != IoOp::Read) {
            healthy = false;
            out << "shard " << shard.id << " PREFETCHING inconsistent;";
          }
          break;
        case ShardState::InPinned:
          if (shard.slot < 0 || !shard.pinned || shard.io) {
            healthy = false;
            out << "shard " << shard.id << " IN_PINNED inconsistent;";
          }
          break;
        case ShardState::OnDevice:
          if (!shard.device || shard.slot != -1 || shard.pinned || shard.io) {
            healthy = false;
            out << "shard " << shard.id << " ON_DEVICE inconsistent;";
          }
          device_bytes_sum += shard.bytes;
          break;
        case ShardState::Evicting:
          if (shard.slot < 0 || !shard.pinned || !shard.io ||
              shard.io->op != IoOp::Write) {
            healthy = false;
            out << "shard " << shard.id << " EVICTING inconsistent;";
          }
          break;
      }
      if (shard.pins < 0) {
        healthy = false;
        out << "shard " << shard.id << " negative pin count;";
      }
    }

    std::size_t occupied_slots = 0;
    for (const Slot& slot : slots_) {
      if (!slot.occupied) {
        continue;
      }
      ++occupied_slots;
      if (slot.shard_id == kInvalidShard) {
        healthy = false;
        out << "slot " << slot.index << " occupied without shard;";
        continue;
      }
      auto it = shards_.find(slot.shard_id);
      if (it == shards_.end() || it->second->slot != slot.index) {
        healthy = false;
        out << "slot " << slot.index << " ownership mismatch;";
      }
    }
    if (occupied_slots != pinned_used_) {
      healthy = false;
      out << "pinned accounting mismatch: counted=" << pinned_used_
          << " occupied=" << occupied_slots << ';';
    }
    if (device_bytes_sum != device_used_) {
      healthy = false;
      out << "device accounting mismatch: counted=" << device_used_
          << " summed=" << device_bytes_sum << ';';
    }
    return healthy ? std::string{} : out.str();
  }

  void enforce_invariants_locked() {
    const std::string report = invariant_report_locked();
    if (!report.empty()) {
      throw std::logic_error("storage invariant violation: " + report);
    }
  }

  bool check_invariants(std::string* report) const {
    std::lock_guard<std::mutex> lock(mtx_);
    const std::string result = invariant_report_locked();
    if (report != nullptr) {
      *report = result;
    }
    return result.empty();
  }

  void release_pin(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = shards_.find(id);
    if (it != shards_.end() && it->second->pins > 0) {
      --it->second->pins;
    }
    cv_.notify_all();
  }

  std::uint8_t* lease_data(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = shards_.find(id);
    if (it == shards_.end() || !it->second->device) {
      return nullptr;
    }
    return it->second->device->data();
  }

  void mark_dirty(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = shards_.find(id);
    if (it != shards_.end()) {
      it->second->dirty = true;
      ++it->second->version;
    }
  }

  // -----------------------------------------------------------------------
  // I/O worker
  // -----------------------------------------------------------------------

  void worker_loop() {
    for (;;) {
      std::shared_ptr<IoJob> job;
      {
        std::unique_lock<std::mutex> lock(mtx_);
        cv_.wait(lock, [this] { return workers_stop_ || !queue_.empty(); });
        if (queue_.empty()) {
          if (workers_stop_) {
            return;
          }
          continue;
        }
        job = queue_.front();
        queue_.pop_front();
        job->phase.store(JobPhase::Dequeued);
        cv_.wait(lock, [&] {
          return workers_stop_ || !paused_ || job->cancel_requested.load();
        });
        if (workers_stop_) {
          return;
        }
      }

      if (job->cancel_requested.load()) {
        finish_job(job, JobPhase::Cancelled, "cancelled before start");
        continue;
      }
      execute_job(job);
    }
  }

  void record_start(const std::shared_ptr<IoJob>& job) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = shards_.find(job->shard_id);
    if (it != shards_.end()) {
      if (job->op == IoOp::Read) {
        ++it->second->read_count;
      } else {
        ++it->second->write_count;
      }
    }
    if (job->op == IoOp::Read) {
      ++stats_.read_jobs_started;
    } else {
      ++stats_.write_jobs_started;
    }
  }

  void finish_job(const std::shared_ptr<IoJob>& job, JobPhase result,
                  const std::string& error) {
    std::lock_guard<std::mutex> lock(mtx_);
    terminate_locked(job, result, error);
    cv_.notify_all();
  }

  bool perform_file_io(const std::shared_ptr<IoJob>& job, std::string& error) {
    if (job->op == IoOp::Read) {
      std::ifstream input(job->path, std::ios::binary);
      if (!input) {
        error = "cannot open NVMe file for read: " + job->path;
        return false;
      }
      input.read(reinterpret_cast<char*>(job->buffer->data()),
                 static_cast<std::streamsize>(job->bytes));
      const std::streamsize got = input.gcount();
      if (got != static_cast<std::streamsize>(job->bytes) || !input.good()) {
        error = "short read on " + job->path + ": got " + std::to_string(got) +
                " expected " + std::to_string(job->bytes);
        return false;
      }
      return true;
    }

    std::ofstream output(job->path, std::ios::binary | std::ios::trunc);
    if (!output) {
      error = "cannot open NVMe file for write: " + job->path;
      return false;
    }
    output.write(reinterpret_cast<const char*>(job->buffer->data()),
                 static_cast<std::streamsize>(job->bytes));
    output.flush();
    if (!output) {
      error = "write failed on " + job->path;
      return false;
    }
    output.close();
    if (!output) {
      error = "close failed on " + job->path;
      return false;
    }
    return true;
  }

  void execute_job(const std::shared_ptr<IoJob>& job) {
    job->phase.store(JobPhase::Running);
    job->started_at = Clock::now();
    record_start(job);

    if (cfg_.on_io_start) {
      try {
        cfg_.on_io_start(job->shard_id, job->op);
      } catch (const std::exception& ex) {
        finish_job(job, JobPhase::Failed,
                   std::string("io start hook threw: ") + ex.what());
        return;
      } catch (...) {
        finish_job(job, JobPhase::Failed, "io start hook threw unknown exception");
        return;
      }
    }

    const auto delay =
        job->op == IoOp::Read ? cfg_.io_read_delay : cfg_.io_write_delay;
    if (delay.count() > 0) {
      std::this_thread::sleep_for(delay);
    }

    bool injected_fault = false;
    if (cfg_.fault_inject) {
      try {
        injected_fault = cfg_.fault_inject(job->shard_id, job->op);
      } catch (...) {
        injected_fault = true;
      }
    }
    if (injected_fault) {
      finish_job(job, JobPhase::Failed,
                 "injected " + std::string(io_op_name(job->op)) + " fault");
      return;
    }

    std::string error;
    if (!perform_file_io(job, error)) {
      finish_job(job, JobPhase::Failed, error);
      return;
    }
    finish_job(job, JobPhase::Done, {});
  }

  static constexpr int kMaxReadAttempts = 3;

  StorageConfig cfg_;
  mutable std::mutex mtx_;
  std::condition_variable cv_;
  std::deque<std::shared_ptr<IoJob>> queue_;
  std::vector<std::thread> workers_;
  std::vector<Slot> slots_;
  std::unordered_map<std::uint64_t, std::unique_ptr<Shard>> shards_;
  Stats stats_;
  std::vector<std::string> bg_errors_;
  std::vector<JobTrace> traces_;
  std::size_t slot_capacity_ = 0;
  std::uint64_t job_seq_ = 0;
  std::uint64_t clock_ = 0;
  std::size_t device_used_ = 0;
  std::size_t pinned_used_ = 0;
  std::uint64_t active_jobs_ = 0;
  bool workers_stop_ = false;
  bool closed_ = false;
  bool paused_ = false;
};

// ---------------------------------------------------------------------------
// ShardLease
// ---------------------------------------------------------------------------

ShardLease::~ShardLease() {
  if (active_) {
    release();
  }
}

ShardLease::ShardLease(ShardLease&& other) noexcept {
  manager_ = other.manager_;
  id_ = other.id_;
  size_ = other.size_;
  active_ = other.active_;
  status_ = other.status_;
  message_ = std::move(other.message_);
  other.manager_ = nullptr;
  other.id_ = 0;
  other.size_ = 0;
  other.active_ = false;
  other.status_ = Status::Ok;
}

ShardLease& ShardLease::operator=(ShardLease&& other) noexcept {
  if (this != &other) {
    if (active_) {
      release();
    }
    manager_ = other.manager_;
    id_ = other.id_;
    size_ = other.size_;
    active_ = other.active_;
    status_ = other.status_;
    message_ = std::move(other.message_);
    other.manager_ = nullptr;
    other.id_ = 0;
    other.size_ = 0;
    other.active_ = false;
    other.status_ = Status::Ok;
  }
  return *this;
}

std::uint8_t* ShardLease::data() {
  if (!active_ || manager_ == nullptr) {
    return nullptr;
  }
  return manager_->lease_data(id_);
}

const std::uint8_t* ShardLease::data() const {
  if (!active_ || manager_ == nullptr) {
    return nullptr;
  }
  return manager_->lease_data(id_);
}

void ShardLease::mark_dirty() {
  if (active_ && manager_ != nullptr) {
    manager_->lease_mark_dirty(id_);
  }
}

void ShardLease::release() {
  if (active_ && manager_ != nullptr) {
    manager_->lease_release(id_);
  }
  active_ = false;
  manager_ = nullptr;
}

// ---------------------------------------------------------------------------
// StorageManager public facade
// ---------------------------------------------------------------------------

StorageManager::StorageManager(StorageConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {
  impl_->start_workers();
}

StorageManager::~StorageManager() {
  if (impl_) {
    impl_->shutdown();
  }
}

Status StorageManager::register_shard(std::uint64_t id, std::size_t bytes) {
  return impl_->register_shard(id, bytes);
}

Status StorageManager::seed_shard(std::uint64_t id,
                                  const std::vector<std::uint8_t>& data) {
  return impl_->seed_shard(id, data);
}

Status StorageManager::register_shard_with_fill(std::uint64_t id,
                                               std::size_t bytes,
                                               std::uint8_t fill) {
  return impl_->register_with_fill(id, bytes, fill);
}

Status StorageManager::prefetch(std::uint64_t id) {
  return impl_->prefetch(id);
}

std::size_t StorageManager::lookahead(
    const std::vector<std::uint64_t>& sequence, std::size_t current_index) {
  return impl_->lookahead(sequence, current_index);
}

ShardLease StorageManager::acquire(std::uint64_t id) {
  ShardLease lease;
  lease.manager_ = this;
  lease.id_ = id;
  const AcquireOutcome outcome = impl_->acquire(id);
  lease.status_ = outcome.status;
  lease.message_ = std::move(outcome.message);
  lease.size_ = outcome.bytes;
  lease.active_ = (outcome.status == Status::Ok);
  return lease;
}

Status StorageManager::evict(std::uint64_t id) {
  return impl_->evict(id);
}

Status StorageManager::flush_dirty() {
  return impl_->flush_dirty();
}

Status StorageManager::drain() {
  return impl_->drain();
}

std::size_t StorageManager::cancel_pending_prefetches() {
  return impl_->cancel_pending_prefetches();
}

void StorageManager::pause_io() {
  impl_->pause_io();
}

void StorageManager::resume_io() {
  impl_->resume_io();
}

bool StorageManager::io_paused() const {
  return impl_->io_paused();
}

void StorageManager::shutdown() {
  impl_->shutdown();
}

Stats StorageManager::stats() const {
  return impl_->stats_snapshot();
}

Snapshot StorageManager::snapshot() const {
  return impl_->snapshot();
}

std::vector<JobTrace> StorageManager::job_traces() const {
  return impl_->traces();
}

std::vector<std::string> StorageManager::take_background_errors() {
  return impl_->take_errors();
}

bool StorageManager::check_invariants(std::string* report) const {
  return impl_->check_invariants(report);
}

std::string StorageManager::nvme_path(std::uint64_t id) const {
  return impl_->path_for(id);
}

void StorageManager::lease_release(std::uint64_t id) {
  impl_->release_pin(id);
}

std::uint8_t* StorageManager::lease_data(std::uint64_t id) {
  return impl_->lease_data(id);
}

void StorageManager::lease_mark_dirty(std::uint64_t id) {
  impl_->mark_dirty(id);
}

}  // namespace gsb::storage
