// SPDX-License-Identifier: MIT
//
// gsb::storage -- embeddable C++17 three-tier (Device / Pinned Host / NVMe File)
// asynchronous prefetch and swap-out scheduler for layer-wise training runtimes
// (DeepSpeed ZeRO-Infinity / offload style).
//
// The library is header+source, depends only on the C++17 standard library and
// is thread-safe.  "Device" and "Pinned Host" are simulated with bounded byte
// buffers and fixed slot pools so the scheduling logic can be tested on any
// machine; on a real deployment the device buffers map to GPU memory and the
// pinned slot storage to cudaHostAlloc / mlock'ed pages.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace gsb::storage {

// Per-shard lifecycle.  Every transition is performed under the manager lock
// and every resident byte/slot is accounted against the hard budgets.
enum class ShardState : int {
  OnNvme = 0,       // durable file only, no host/device residency
  Prefetching = 1,  // NVMe -> pinned slot I/O in flight (slot reserved)
  InPinned = 2,     // clean copy resident in a pinned pool slot
  OnDevice = 3,     // working copy resident in the device byte budget
  Evicting = 4      // dirty device copy -> pinned slot -> NVMe writeback
};

const char* state_name(ShardState state);

enum class IoOp : int { Read = 0, Write = 1 };
const char* io_op_name(IoOp op);

// Lifecycle phase of an individual asynchronous I/O job.
enum class JobPhase : int {
  Queued = 0,    // waiting in the executor queue
  Dequeued = 1,  // picked by a worker, gate not yet passed
  Running = 2,   // executing (delay / hook / file I/O)
  Done = 3,
  Failed = 4,
  Cancelled = 5
};

// Policy used when an acquire meets a shard that is currently being written
// back (a potential RAW hazard across iterations).
enum class RawMode : int {
  // Wait for the writeback to become durable, then reload the fresh file.
  WaitForDurable = 0,
  // If the write job has not started yet, cancel it and hand the authoritative
  // in-memory buffer straight to the new device lease.  Otherwise fall back to
  // WaitForDurable.
  HandoffQueued = 1
};

enum class Status : int {
  Ok = 0,
  InvalidArgument = 1,
  NotFound = 2,
  Busy = 3,
  BudgetExhausted = 4,
  IoError = 5,
  Cancelled = 6,
  Shutdown = 7,
  InternalError = 8
};

const char* status_name(Status status);

struct StorageConfig {
  // Directory that holds one `<id>.bin` file per registered shard.  Created
  // automatically.  Must be writable by the process.
  std::string nvme_dir;

  // Hard cap on bytes simultaneously resident in the simulated device tier.
  // A single shard must fit (shard bytes <= this value).
  std::size_t device_budget_bytes = 1u << 20;

  // Hard cap on pinned-host slots.  Each resident pinned copy (prefetch target
  // or swap-out source) consumes exactly one slot.
  std::size_t pinned_pool_slots = 4;

  // Capacity in bytes of every pinned slot.  0 => automatically sized to the
  // largest registered shard.
  std::size_t pinned_slot_bytes = 0;

  // Lookahead window K: each lookahead(seq, i) call prefetches seq[i+1..i+K].
  std::size_t lookahead_k = 2;

  // Simulated NVMe latency injected inside I/O jobs (kept small in tests).
  std::chrono::microseconds io_read_delay{0};
  std::chrono::microseconds io_write_delay{0};

  // Number of background I/O worker threads.  1 gives strict per-executor
  // ordering; the scheduler additionally serialises per-shard hazards.
  unsigned io_threads = 1;

  RawMode raw_mode = RawMode::WaitForDurable;

  // Optional fault injection.  Returning true fails the corresponding job with
  // Status::IoError.  Invoked on an I/O worker; must be thread-safe and must
  // not call back into the manager.
  std::function<bool(std::uint64_t shard_id, IoOp op)> fault_inject;

  // Invoked on an I/O worker immediately when a job starts, before the
  // simulated delay and file operation.  Test code may block here to build
  // deterministic scheduling gates.  Must not call back into the manager.
  std::function<void(std::uint64_t shard_id, IoOp op)> on_io_start;
};

struct Stats {
  std::uint64_t prefetch_intents = 0;
  std::uint64_t read_jobs_started = 0;
  std::uint64_t write_jobs_started = 0;
  std::uint64_t read_bytes = 0;
  std::uint64_t write_bytes = 0;
  // Requests that reused an in-flight prefetch or a resident copy instead of
  // issuing a new I/O.
  std::uint64_t dedup_reuses = 0;
  std::uint64_t device_hits = 0;
  std::uint64_t pinned_promotions = 0;
  std::uint64_t raw_barrier_waits = 0;
  std::uint64_t raw_handoffs = 0;
  std::uint64_t device_evictions = 0;
  std::uint64_t clean_drops = 0;
  std::uint64_t dirty_writebacks = 0;
  std::uint64_t cancelled_jobs = 0;
  std::uint64_t failed_jobs = 0;
  std::uint64_t peak_device_bytes = 0;
  std::uint64_t peak_pinned_slots = 0;
};

struct ShardInfo {
  std::uint64_t id = 0;
  std::size_t bytes = 0;
  ShardState state = ShardState::OnNvme;
  // Active ShardLease count (pin reference count).  Pinned shards are never
  // selected for eviction.
  std::int64_t pin_count = 0;
  bool dirty = false;
  int pinned_slot = -1;
  JobPhase active_job = JobPhase::Queued;
  std::uint64_t version = 0;
  // Number of read/write I/O jobs that actually started for this shard.
  std::uint64_t read_io_count = 0;
  std::uint64_t write_io_count = 0;
  std::string last_error;
};

struct Snapshot {
  std::size_t device_used_bytes = 0;
  std::size_t device_budget_bytes = 0;
  std::size_t pinned_used_slots = 0;
  std::size_t pinned_pool_slots = 0;
  std::vector<ShardInfo> shards;
};

struct JobTrace {
  std::uint64_t job_id = 0;
  std::uint64_t shard_id = 0;
  IoOp op = IoOp::Read;
  JobPhase result = JobPhase::Done;
  std::chrono::steady_clock::time_point started_at;
  std::chrono::steady_clock::time_point finished_at;
};

// RAII pin + device access for one shard.  The shard stays OnDevice and cannot
// be evicted while the lease is alive.  Destruction releases the pin; the
// dirty flag drives asynchronous swap-out before any later eviction.
class StorageManager;

class ShardLease {
public:
  ShardLease() = default;
  ~ShardLease();
  ShardLease(ShardLease&& other) noexcept;
  ShardLease& operator=(ShardLease&& other) noexcept;
  ShardLease(const ShardLease&) = delete;
  ShardLease& operator=(const ShardLease&) = delete;

  bool ok() const { return status_ == Status::Ok && active_; }
  Status status() const { return status_; }
  const std::string& message() const { return message_; }
  std::uint64_t id() const { return id_; }
  std::size_t size() const { return size_; }

  // Mutable device-resident bytes (simulated device memory).  Valid only while
  // ok(); writes are visible to the manager and must be followed by
  // mark_dirty() before release for them to be written back.
  std::uint8_t* data();
  const std::uint8_t* data() const;

  // Mark the device copy modified (gradients / optimizer state update).
  void mark_dirty();

  // Release the pin early; idempotent.
  void release();

private:
  friend class StorageManager;
  StorageManager* manager_ = nullptr;
  std::uint64_t id_ = 0;
  std::size_t size_ = 0;
  bool active_ = false;
  Status status_ = Status::Ok;
  std::string message_;
};

class StorageManager {
public:
  explicit StorageManager(StorageConfig config);
  ~StorageManager();
  StorageManager(const StorageManager&) = delete;
  StorageManager& operator=(const StorageManager&) = delete;

  // Register a shard and create its NVMe file zero-filled.  `bytes` must be
  // <= device_budget_bytes and <= pinned_slot_bytes (or the auto slot size).
  Status register_shard(std::uint64_t id, std::size_t bytes);

  // Overwrite the NVMe file of a registered shard with exactly `data.size()`
  // bytes (must equal the registered size).  Used to seed known patterns.
  Status seed_shard(std::uint64_t id, const std::vector<std::uint8_t>& data);

  // Register and seed with a uniform fill byte.
  Status register_shard_with_fill(std::uint64_t id, std::size_t bytes,
                                  std::uint8_t fill);

  // Enqueue a speculative prefetch for one shard.  Idempotent/deduplicating:
  // an in-flight prefetch or a resident copy is reused and no second I/O is
  // started.
  Status prefetch(std::uint64_t id);

  // Issue lookahead prefetches for sequence[current_index+1 .. +K].  Returns
  // the number of new prefetch jobs actually launched (duplicates counted as
  // dedup reuses).  Unknown ids are ignored.
  std::size_t lookahead(const std::vector<std::uint64_t>& sequence,
                         std::size_t current_index);

  // Pin and materialise the shard on the device, waiting for any in-flight
  // prefetch or RAW writeback barrier.  The returned lease is invalid (see
  // ShardLease::status()) on failure; no resources leak.
  ShardLease acquire(std::uint64_t id);

  // Explicitly swap an unpinned resident shard out through a pinned slot to
  // NVMe (dirty data is written first).  Returns Busy while pinned.
  Status evict(std::uint64_t id);

  // Start writeback for every dirty resident shard and wait for all I/O jobs
  // (prefetch reads and writebacks) to complete.  Returns IoError if any job
  // failed since the last take_background_errors() drain point.
  Status flush_dirty();

  // Wait until the executor queue and all jobs are drained.
  Status drain();

  // Cancel queued (not yet started) speculative read prefetches.  In-flight
  // jobs run to completion and settle their state.  Returns the number of
  // queued jobs removed.
  std::size_t cancel_pending_prefetches();

  // Scheduling gates used by deterministic tests (and useful as flow control):
  // while paused, workers finish the running job but do not start new ones.
  void pause_io();
  void resume_io();
  bool io_paused() const;

  // Drain outstanding I/O and stop worker threads.  Idempotent; the destructor
  // calls it.  After shutdown all operations return Status::Shutdown.
  void shutdown();

  Stats stats() const;
  Snapshot snapshot() const;
  std::vector<JobTrace> job_traces() const;

  // Return and clear background job error messages (failed reads/writes).
  std::vector<std::string> take_background_errors();

  // Verify every accounting/state invariant; returns true iff healthy.  When
  // `report` is non-null it receives a human-readable description on failure.
  bool check_invariants(std::string* report = nullptr) const;

  // NVMe file path used for a shard (useful for tests that inspect the file).
  std::string nvme_path(std::uint64_t id) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;

  friend class ShardLease;
  void lease_release(std::uint64_t id);
  std::uint8_t* lease_data(std::uint64_t id);
  void lease_mark_dirty(std::uint64_t id);
};

}  // namespace gsb::storage
