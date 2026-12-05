// SPDX-License-Identifier: MIT
//
// zil.hpp - Embeddable C++17 ZIL (ZFS Intent Log) transaction log and
// crash-replay core. Standard library only.
//
// The library models the OpenZFS ZIL concepts used by the task:
//   - typed intent transactions (itx): TX_CREATE/TX_WRITE/TX_TRUNCATE/
//     TX_RENAME/TX_UNLINK/TX_SETATTR, each bound to a transaction group (txg);
//   - log write blocks (lwb) chained through a zio_eck footer carrying the
//     block magic, the logical sequence number zl_seq, a CRC-32 checksum and
//     the pre-allocated next block address;
//   - WR_COPIED (small write inline in the lwb) vs WR_INDIRECT (large write
//     referenced by an indirect data block pointer) write routing;
//   - precise truncation of torn tail blocks (SLOG power loss) and stale
//     previous-generation residual blocks;
//   - TXG watermark (synced_txg) driven reclaim and ordered, idempotent
//     replay of only txg > synced_txg records.

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace zil {

// On-disk magic values (little-endian wire encoding).
inline constexpr uint32_t kLwbMagic = 0x5A4C5742u;    // "ZLWB"
inline constexpr uint32_t kEckMagic = 0x45434B31u;     // "ECK1"
inline constexpr uint32_t kAnchorMagic = 0x5A494C41u;   // "ZILA"

inline constexpr uint32_t kWireVersion = 1u;
inline constexpr uint32_t kDefaultBlockSize = 4096u;

// Fixed regions inside every lwb block.
inline constexpr uint32_t kChainHeaderBytes = 128u;
inline constexpr uint32_t kEckFooterBytes = 64u;

inline constexpr uint64_t kInvalidAddr = UINT64_C(0xFFFFFFFFFFFFFFFF);
inline constexpr uint64_t kAnchorBlockAddr = 0;
inline constexpr uint64_t kFirstLwbAddr = 1;

inline constexpr size_t kDefaultInlineMaxBytes = 256;

// File attribute valid mask bits for TX_SETATTR.
inline constexpr uint32_t kAttrMode = 1u << 0;
inline constexpr uint32_t kAttrUid = 1u << 1;
inline constexpr uint32_t kAttrGid = 1u << 2;
inline constexpr uint32_t kAttrSize = 1u << 3;

// Intent transaction record types (mirror the OpenZFS TX_* vocabulary).
enum class ItxType : uint8_t {
  TX_CREATE = 1,
  TX_WRITE = 2,
  TX_TRUNCATE = 3,
  TX_RENAME = 4,
  TX_UNLINK = 5,
  TX_SETATTR = 6,
};

// Write data routing for TX_WRITE records.
enum class WriteRoute : uint8_t {
  WR_COPIED = 0,     // payload is copied inline into the lwb record
  WR_INDIRECT = 1,   // payload lives in an indirect data block
};

// Why chain validation stopped at a particular block.
enum class ChainFault : uint8_t {
  None = 0,
  BlankPreallocatedSlot,  // pre-allocated successor never got a full write
  BadMagic,               // torn/garbage block or missing ECK
  BadChecksum,            // CRC mismatch (half-written / corrupted)
  SeqDiscontinuity,       // zl_seq is not the expected contiguous value
  GenerationMismatch,     // block belongs to a stale previous generation
  SelfAddrMismatch,       // block header self address != traversal address
  AddressOutOfRange,       // next pointer escapes the SLOG device
  MalformedRecords,        // block is checksum-valid but records are unreadable
};

struct FileAttrs {
  uint32_t mode = 0644u;
  uint32_t uid = 0;
  uint32_t gid = 0;
  uint64_t size = 0;
  uint32_t valid_mask = 0;  // bitwise OR of kAttr*
};

// One intent transaction. Every record is bound to a txg number and carries
// a monotonic record sequence used for replay deduplication.
struct ItxRecord {
  uint64_t txg = 0;
  uint64_t rec_seq = 0;
  uint64_t object_id = 0;
  ItxType type = ItxType::TX_CREATE;

  // Primary path: target for CREATE/WRITE/TRUNCATE/UNLINK/SETATTR, source
  // path for RENAME. Stored normalized (leading '/', no duplicate slashes).
  std::string path;

  // TX_CREATE
  uint32_t create_mode = 0644u;

  // TX_WRITE
  uint64_t write_offset = 0;
  WriteRoute write_route = WriteRoute::WR_COPIED;
  std::vector<uint8_t> write_data;  // inline payload for WR_COPIED
  uint64_t indirect_addr = 0;       // data-store offset for WR_INDIRECT
  uint64_t indirect_len = 0;
  uint32_t indirect_crc = 0;

  // TX_TRUNCATE
  uint64_t truncate_size = 0;

  // TX_RENAME
  std::string rename_new_path;

  // TX_SETATTR
  FileAttrs attrs;
};

struct ZilConfig {
  uint32_t block_size = kDefaultBlockSize;
  // Writes whose payload is <= inline_max_bytes use WR_COPIED; larger writes
  // use WR_INDIRECT.
  size_t inline_max_bytes = kDefaultInlineMaxBytes;

  bool valid() const;
  size_t record_capacity() const;  // bytes available for framed records
};

// zio_eck footer embedded at the tail of every lwb block.
struct ZioEck {
  uint32_t magic = kEckMagic;
  uint32_t version = kWireVersion;
  uint64_t zl_seq = 0;
  uint32_t checksum = 0;  // CRC-32/IEEE over the whole block, crc field zeroed
  uint64_t next_addr = kInvalidAddr;
};

// A decoded, validated lwb block.
struct LogBlockInfo {
  uint64_t addr = 0;
  uint64_t generation = 1;
  uint64_t txg_min = 0;
  uint64_t txg_max = 0;
  uint32_t record_count = 0;
  uint32_t used_bytes = 0;
  ZioEck eck{};
  std::vector<ItxRecord> records;
  std::vector<uint8_t> raw;  // exact on-device bytes
};

// Result of walking an lwb chain from the anchor head. `blocks` is the valid
// contiguous prefix; validation stops at `fault_addr` when `fault != None`.
struct ChainScan {
  std::vector<LogBlockInfo> blocks;
  ChainFault fault = ChainFault::None;
  uint64_t fault_addr = kInvalidAddr;
  uint64_t expected_seq = 0;
  uint64_t found_seq = 0;
  uint64_t generation = 1;
  bool terminal = false;  // last valid block has next_addr == kInvalidAddr
};

struct RecoveryReport {
  ChainScan scan;
  bool truncated = false;
  uint64_t truncated_at = kInvalidAddr;
  std::vector<ItxRecord> records;  // records of the valid prefix, in order
};

struct ReplayReport {
  uint64_t seen = 0;
  uint64_t applied = 0;
  uint64_t skipped_synced = 0;
  uint64_t dedup_skipped = 0;
  uint64_t indirect_resolved = 0;
};

// Persistent anchor (log superblock) stored at SLOG block 0.
struct AnchorInfo {
  uint64_t generation = 1;
  uint64_t head_addr = kInvalidAddr;
  uint64_t tail_addr = kInvalidAddr;
  uint64_t head_seq = 0;
  uint64_t next_rec_seq = 1;
  uint64_t synced_txg = 0;
};

class ZilException : public std::runtime_error {
 public:
  explicit ZilException(const std::string& message) : std::runtime_error(message) {}
};

class DeviceException : public ZilException {
 public:
  explicit DeviceException(const std::string& message) : ZilException(message) {}
};

class CodecException : public ZilException {
 public:
  explicit CodecException(const std::string& message) : ZilException(message) {}
};

// CRC-32/IEEE (same polynomial as zlib/PNG).
uint32_t crc32Ieee(const uint8_t* data, size_t length);

// Abstract byte-addressable block device backing the SLOG. Addresses in the
// lwb chain are block indices; byte offset = addr * config.block_size.
class IBlockDevice {
 public:
  virtual ~IBlockDevice() = default;
  virtual uint64_t byteSize() const = 0;
  virtual void readBytes(uint64_t offset, uint8_t* destination,
                         size_t length) const = 0;
  virtual void writeBytes(uint64_t offset, const uint8_t* source, size_t length) = 0;
  // Durability barrier. Memory devices are immediately persistent; real
  // backends override this with a flush/fsync.
  virtual void flush() {}
};

// In-memory SLOG device (zero-initialized, deterministic).
class MemoryBlockDevice : public IBlockDevice {
 public:
  explicit MemoryBlockDevice(uint64_t byte_size);

  uint64_t byteSize() const override;
  void readBytes(uint64_t offset, uint8_t* destination,
                 size_t length) const override;
  void writeBytes(uint64_t offset, const uint8_t* source, size_t length) override;
  void flush() override;

  const std::vector<uint8_t>& storage() const;
  void setByte(uint64_t offset, uint8_t value);  // fault injection / crafting

 private:
  std::vector<uint8_t> storage_;
};

// Append-only byte store backing WR_INDIRECT payload blocks.
class IDataStore {
 public:
  virtual ~IDataStore() = default;
  // Appends payload and returns its byte address; `checksum` receives CRC-32.
  virtual uint64_t appendData(const uint8_t* data, size_t length,
                             uint32_t& checksum) = 0;
  // Reads payload and verifies the stored checksum.
  virtual std::vector<uint8_t> readData(uint64_t address, size_t length,
                                        uint32_t expected_checksum) = 0;
};

class MemoryDataStore : public IDataStore {
 public:
  explicit MemoryDataStore(uint64_t initial_capacity = 0);

  uint64_t appendData(const uint8_t* data, size_t length,
                      uint32_t& checksum) override;
  std::vector<uint8_t> readData(uint64_t address, size_t length,
                                uint32_t expected_checksum) override;
  uint64_t size() const;

 private:
  std::vector<uint8_t> storage_;
};

// Encodes one complete lwb block (header + framed records + zio_eck).
struct EncodeBlockInput {
  uint64_t addr = 0;
  uint64_t generation = 1;
  uint64_t zl_seq = 1;
  uint64_t next_addr = kInvalidAddr;
  std::vector<ItxRecord> records;
};

std::vector<uint8_t> encodeLogBlock(const ZilConfig& config,
                                   const EncodeBlockInput& input);

// Decodes a block buffer (magic/CRC are NOT re-verified here; use
// checkLogBlock for validation). Throws CodecException on malformed framing.
LogBlockInfo decodeLogBlock(const ZilConfig& config, uint64_t addr,
                            const uint8_t* block, size_t length);

// Validates a single block read from `device`: magic, CRC, contiguous seq,
// generation and self address, then record framing.
struct BlockCheck {
  LogBlockInfo block;
  ChainFault fault = ChainFault::None;
  uint64_t found_seq = 0;
};

BlockCheck checkLogBlock(const ZilConfig& config, const IBlockDevice& device,
                         uint64_t addr, uint64_t expected_seq,
                         uint64_t expected_generation);

// Anchor codec (used by ZilLog and by tests that craft fault scenarios).
std::vector<uint8_t> encodeAnchorBlock(const ZilConfig& config,
                                       const AnchorInfo& anchor);
bool decodeAnchorBlock(const ZilConfig& config, const uint8_t* block,
                       size_t length, AnchorInfo& out);

// Replay target: the main pool filesystem state. Implementations must make
// every apply() idempotent so a log replayed twice converges to one state.
class IReplayTarget {
 public:
  virtual ~IReplayTarget() = default;
  virtual void apply(const ItxRecord& record) = 0;
};

// Reference in-memory POSIX-like filesystem used as the main-pool target and
// as an executable specification of idempotent replay semantics.
class SimulatedFileSystem : public IReplayTarget {
 public:
  SimulatedFileSystem() = default;

  uint64_t allocateObjectId();
  void apply(const ItxRecord& record) override;

  bool exists(const std::string& path) const;
  uint64_t objectId(const std::string& path) const;
  uint64_t fileSize(const std::string& path) const;
  uint32_t fileMode(const std::string& path) const;
  uint32_t fileUid(const std::string& path) const;
  uint32_t fileGid(const std::string& path) const;
  std::vector<uint8_t> readFile(const std::string& path) const;
  size_t fileCount() const;
  // Deterministic CRC over all entries; used to prove replay convergence.
  uint64_t stateChecksum() const;
  void clear();

 private:
  struct Entry {
    uint64_t object_id = 0;
    uint32_t mode = 0644u;
    uint32_t uid = 0;
    uint32_t gid = 0;
    uint64_t size = 0;
    std::vector<uint8_t> data;
  };

  const Entry& requireEntry(const std::string& path) const;
  Entry& requireEntryMutable(const std::string& path);

  std::map<std::string, Entry> entries_;
  uint64_t next_object_id_ = 1;
};

class ZilLog;

// Ordered replay engine. `replay()` applies records with txg > synced_txg
// (crash recovery); `applyUpTo()` applies records with txg <= max_txg
// (main-pool TXG sync). A Replayer deduplicates by (txg, rec_seq) within one
// instance; the target itself is additionally idempotent across instances.
class Replayer {
 public:
  Replayer(IReplayTarget& target, IDataStore* data_store = nullptr);

  ReplayReport replay(const std::vector<ItxRecord>& records,
                      uint64_t synced_txg);
  ReplayReport applyUpTo(const std::vector<ItxRecord>& records,
                         uint64_t max_txg);
  ReplayReport replayLog(ZilLog& log, uint64_t synced_txg);
  void resetDedup();

 private:
  void applyOne(const ItxRecord& record, ReplayReport& report);
  static uint64_t dedupKey(uint64_t txg, uint64_t rec_seq);

  IReplayTarget& target_;
  IDataStore* data_store_;
  std::vector<uint64_t> seen_keys_;  // sorted unique dedup keys
};

// The ZIL log manager: appends itx records into chained lwb blocks, persists
// the anchor, scans/validates the chain, truncates bad tails and reclaims
// synced TXG prefixes by compaction.
class ZilLog {
 public:
  ZilLog(IBlockDevice& slog, IDataStore* data_store, ZilConfig config = {});

  const ZilConfig& config() const noexcept;
  uint64_t generation() const;
  uint64_t syncedTxg() const;
  bool anchorPresent() const;
  uint64_t headAddr() const;
  uint64_t tailAddr() const;
  uint64_t nextRecordSeq() const;
  IBlockDevice& device() noexcept;

  // Read-only chain validation (no device mutation).
  ChainScan scan() const;

  // Scan, precisely truncate the first bad/dangling block, persist the
  // repaired anchor and adopt the surviving tail block for further appends.
  RecoveryReport recover();

  // Append one itx. TX_WRITE routing (WR_COPIED/WR_INDIRECT) is decided from
  // payload size versus config.inline_max_bytes; indirect payloads are
  // written to the data store here.
  void append(ItxRecord record);

  // Convenience builder for a TX_WRITE.
  void appendWrite(uint64_t txg, uint64_t object_id, std::string path,
                   uint64_t offset, const std::vector<uint8_t>& data);

  // Durability boundary: seal the active lwb with a pre-allocated successor
  // pointer and persist it (fsync/O_SYNC commit point).
  void flush();

  // Cleanly terminate the chain: seal the active block with next_addr =
  // kInvalidAddr (and fix a dangling pre-allocated link after a flush).
  void close();

  void markSyncedTxg(uint64_t txg);

  // Remove all records with txg <= synced_txg by repacking the surviving
  // suffix into a fresh contiguous chain; returns the number of records
  // reclaimed. Old blocks are recycled by the allocator.
  uint64_t reclaimUpTo(uint64_t synced_txg);

  // Decoded records of the currently durable chain (unflushed appends are
  // not included).
  std::vector<ItxRecord> durableRecords() const;

  WriteRoute routeFor(size_t data_length) const;

 private:
  struct OpenBlock {
    std::vector<uint8_t> buffer;
    uint64_t addr = kInvalidAddr;
    uint64_t seq = 0;
    uint64_t generation = 1;
    uint32_t used = 0;
    uint32_t count = 0;
    uint64_t txg_min = 0;
    uint64_t txg_max = 0;
    bool dirty = false;
  };

  AnchorInfo readAnchor() const;
  void writeAnchor();
  uint64_t allocateAddr();
  void initFreshBlock(OpenBlock& block, uint64_t addr, uint64_t seq);
  void sealBlock(OpenBlock& block, uint64_t next_addr) const;
  void writeBlock(const OpenBlock& block) const;
  void adoptBlock(const LogBlockInfo& info);
  void patchTerminalAndWrite(LogBlockInfo& last);
  void rolloverIfNeeded(size_t framed_size);

  IBlockDevice& device_;
  IDataStore* data_store_;
  ZilConfig config_;

  std::vector<uint8_t> anchor_buffer_;
  bool anchor_present_ = false;
  AnchorInfo anchor_;

  uint64_t bump_addr_ = kFirstLwbAddr + 1;
  std::vector<uint64_t> free_addrs_;

  OpenBlock current_;

  // Retained previous flushed block so close() can clear its dangling link.
  bool has_last_flushed_ = false;
  uint64_t last_flushed_addr_ = kInvalidAddr;
  std::vector<uint8_t> last_flushed_buffer_;
};

// High-level facade wiring SLOG device + indirect data store + main pool FS
// + TXG watermark. Suitable for embedding and for the end-to-end tests.
class ZilEngine {
 public:
  ZilEngine(IBlockDevice& slog, IDataStore& data_store,
            SimulatedFileSystem& main_pool, ZilConfig config = {});

  RecoveryReport openAndRecover();
  RecoveryReport recoverLog();

  uint64_t currentTxg() const;
  void setCurrentTxg(uint64_t txg);
  void advanceTxg();

  uint64_t syncedTxg() const;

  // Sync operations (itx bound to current_txg_); call commit() to flush the
  // lwb to the SLOG durability boundary.
  uint64_t createFile(const std::string& path, uint32_t mode = 0644u);
  void writeFile(const std::string& path, uint64_t offset,
                 const std::vector<uint8_t>& data);
  void truncateFile(const std::string& path, uint64_t new_size);
  void renamePath(const std::string& from, const std::string& to);
  void unlinkPath(const std::string& path);
  void setAttributes(const std::string& path, const FileAttrs& attrs);
  void commit();

  // Simulate the main pool completing TXG `txg`: apply every record with
  // txg <= txg to the main pool idempotently, advance the watermark and
  // optionally reclaim the log prefix.
  ReplayReport syncMainPool(uint64_t txg, bool reclaim = true);

  // Crash recovery: replay only txg > synced_txg onto the main pool.
  ReplayReport replayPending(uint64_t synced_txg);
  ReplayReport recoverAndReplay(uint64_t synced_txg);

  ZilLog& log();
  SimulatedFileSystem& mainPool();
  IDataStore& dataStore();

 private:
  uint64_t oidForPath(const std::string& path);
  ItxRecord baseRecord(ItxType type, std::string path) const;

  IBlockDevice& slog_;
  IDataStore& data_store_;
  SimulatedFileSystem& main_pool_;
  ZilConfig config_;
  std::unique_ptr<ZilLog> log_;

  uint64_t current_txg_ = 1;
  uint64_t synced_txg_ = 0;
  uint64_t next_object_id_ = 1;
  std::map<std::string, uint64_t> path_oids_;
};

// Lexically normalize an absolute POSIX path (collapse slashes, resolve . / ..).
std::string normalizePath(std::string path);

}  // namespace zil
