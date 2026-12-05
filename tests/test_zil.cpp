// End-to-end tests for the ZIL core library.
//
// Coverage mapped to the task requirements:
//   1. test_mixed_copied_indirect        - all six itx types + WR_COPIED /
//      WR_INDIRECT mixed commit and data integrity;
//   2. test_torn_tail_truncation         - SLOG tail half-write tear and
//      precise chain truncation + extent reuse;
//   3. test_stale_generation_residue     - stale previous-generation block;
//   4. test_checksum_corruption          - CRC / seq validation;
//   5. test_partial_txg_reclaim_incremental - synced_txg reclaim + incremental
//      replay of txg > synced_txg;
//   6. test_replay_filters_synced_prefix - watermark filtering without
//      reclaim;
//   7. test_idempotent_replay            - repeated replay convergence.

#include <zil/zil.hpp>

#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

using namespace zil;

namespace zil_test {
int g_checks = 0;
int g_failures = 0;
}  // namespace zil_test

#define CHECK(cond)                                                                 \
  do {                                                                              \
    ++zil_test::g_checks;                                                           \
    if (!(cond)) {                                                                  \
      ++zil_test::g_failures;                                                       \
      std::cerr << "  CHECK failed: " << #cond << " (" << __FILE__ << ":"           \
                << __LINE__ << ")\n";                                               \
    }                                                                               \
  } while (0)

#define CHECK_EQ(a, b)                                                              \
  do {                                                                              \
    auto zil_check_a_ = (a);                                                        \
    auto zil_check_b_ = (b);                                                        \
    ++zil_test::g_checks;                                                           \
    if (!(zil_check_a_ == zil_check_b_)) {                                          \
      ++zil_test::g_failures;                                                       \
      std::cerr << "  CHECK_EQ failed: " << #a << " != " << #b << " at "           \
                << __FILE__ << ":" << __LINE__ << "\n";                              \
    }                                                                               \
  } while (0)

namespace {

constexpr uint32_t kBs = kDefaultBlockSize;

std::vector<uint8_t> bytesOf(const std::string& text) {
  return std::vector<uint8_t>(text.data(), text.data() + text.size());
}

std::vector<uint8_t> patternBytes(size_t length, uint8_t seed) {
  std::vector<uint8_t> result(length);
  for (size_t i = 0; i < length; ++i) {
    result[i] = static_cast<uint8_t>(static_cast<unsigned>(seed) ^
                                     static_cast<unsigned>(i * 31u + 7u));
  }
  return result;
}

ItxRecord makeCreate(uint64_t txg, uint64_t oid, const std::string& path,
                     uint32_t mode = 0644u) {
  ItxRecord record;
  record.txg = txg;
  record.rec_seq = 0;
  record.object_id = oid;
  record.type = ItxType::TX_CREATE;
  record.path = normalizePath(path);
  record.create_mode = mode;
  return record;
}

ItxRecord makeWrite(uint64_t txg, uint64_t oid, const std::string& path,
                     uint64_t offset, std::vector<uint8_t> data) {
  ItxRecord record;
  record.txg = txg;
  record.object_id = oid;
  record.type = ItxType::TX_WRITE;
  record.path = normalizePath(path);
  record.write_offset = offset;
  record.write_data = std::move(data);
  return record;
}

// Simulates a power-loss half-write: the targeted block write lands only its
// valid_prefix bytes; the rest of the block keeps the device's prior contents
// (zeros for a fresh device). The fault fires exactly once.
class TornTailDevice : public IBlockDevice {
 public:
  TornTailDevice(uint64_t byte_size, uint64_t target_block, size_t valid_prefix,
                 uint32_t block_size = kBs)
      : inner_(byte_size),
        target_block_(target_block),
        valid_prefix_(valid_prefix),
        block_size_(block_size) {}

  uint64_t byteSize() const override { return inner_.byteSize(); }

  void readBytes(uint64_t offset, uint8_t* destination,
                 size_t length) const override {
    inner_.readBytes(offset, destination, length);
  }

  void writeBytes(uint64_t offset, const uint8_t* source, size_t length) override {
    const uint64_t target_offset =
        target_block_ * static_cast<uint64_t>(block_size_);
    if (!torn_fired_ && offset == target_offset &&
        length == static_cast<size_t>(block_size_)) {
      torn_fired_ = true;
      inner_.writeBytes(offset, source, valid_prefix_);
      return;
    }
    inner_.writeBytes(offset, source, length);
  }

  void flush() override { inner_.flush(); }

  bool tornFired() const { return torn_fired_; }

 private:
  MemoryBlockDevice inner_;
  uint64_t target_block_;
  size_t valid_prefix_;
  uint32_t block_size_;
  bool torn_fired_ = false;
};

std::vector<ItxRecord> allRecords(const ChainScan& scan) {
  std::vector<ItxRecord> records;
  for (const LogBlockInfo& block : scan.blocks) {
    for (const ItxRecord& record : block.records) {
      records.push_back(record);
    }
  }
  return records;
}

// ---------------------------------------------------------------------------
// 1. Mixed WR_COPIED / WR_INDIRECT commit exercising every itx type.
// ---------------------------------------------------------------------------
void test_mixed_copied_indirect() {
  MemoryBlockDevice slog(64ULL * kBs);
  MemoryDataStore data_store;
  SimulatedFileSystem unused_pool;
  ZilConfig config;
  config.inline_max_bytes = 64;  // >64 byte writes route to WR_INDIRECT

  ZilEngine engine(slog, data_store, unused_pool, config);
  CHECK(engine.openAndRecover().records.empty());
  engine.setCurrentTxg(10);

  const uint64_t oid_a = engine.createFile("/a.txt", 0644u);
  CHECK_EQ(oid_a, 1u);
  engine.writeFile("/a.txt", 0, bytesOf("hello"));  // 5 bytes -> COPIED

  FileAttrs attrs;
  attrs.valid_mask = kAttrMode | kAttrUid | kAttrGid;
  attrs.mode = 0600u;
  attrs.uid = 1000u;
  attrs.gid = 2000u;
  engine.setAttributes("/a.txt", attrs);

  const std::vector<uint8_t> big = patternBytes(4096, 0x11);
  engine.writeFile("/a.txt", 64, big);  // 4096 bytes -> INDIRECT
  engine.truncateFile("/a.txt", 128);

  engine.createFile("/b.txt", 0644u);
  const std::vector<uint8_t> medium = patternBytes(32, 0x22);
  engine.writeFile("/b.txt", 0, medium);  // 32 bytes -> COPIED
  engine.renamePath("/b.txt", "/c.txt");

  engine.createFile("/d.txt", 0644u);
  engine.unlinkPath("/d.txt");

  engine.commit();
  engine.log().close();  // clean terminal chain

  const ChainScan scan = engine.log().scan();
  CHECK_EQ(scan.fault, ChainFault::None);
  CHECK_EQ(scan.blocks.size(), 1u);
  CHECK(scan.terminal);
  CHECK_EQ(scan.blocks[0].eck.zl_seq, 1u);
  CHECK_EQ(scan.blocks[0].eck.next_addr, kInvalidAddr);

  bool saw_copied = false;
  bool saw_indirect = false;
  uint64_t indirect_addr = 0;
  uint64_t indirect_len = 0;
  uint32_t indirect_crc = 0;
  for (const ItxRecord& record : allRecords(scan)) {
    if (record.type == ItxType::TX_WRITE) {
      if (record.write_route == WriteRoute::WR_COPIED) {
        saw_copied = true;
        CHECK(!record.write_data.empty());
      } else {
        saw_indirect = true;
        CHECK(record.write_data.empty());  // payload not duplicated in log
        CHECK_EQ(record.indirect_len, 4096u);
        indirect_addr = record.indirect_addr;
        indirect_len = record.indirect_len;
        indirect_crc = record.indirect_crc;
      }
    }
  }
  CHECK(saw_copied);
  CHECK(saw_indirect);
  CHECK(indirect_len == 4096u);

  // The inline payload really lives in the lwb bytes; the indirect payload
  // is reachable through the pointer + checksum in the record.
  const std::vector<uint8_t> block_raw = scan.blocks[0].raw;
  const std::string haystack(reinterpret_cast<const char*>(block_raw.data()),
                             block_raw.size());
  CHECK(haystack.find("hello") != std::string::npos);
  const std::vector<uint8_t> fetched = data_store.readData(
      indirect_addr, static_cast<size_t>(indirect_len), indirect_crc);
  CHECK(fetched == big);

  // Full ordered crash replay onto a fresh main pool.
  SimulatedFileSystem main_pool;
  Replayer replayer(main_pool, &data_store);
  const ReplayReport report =
      replayer.replay(engine.log().durableRecords(), 0);
  CHECK_EQ(report.seen, 10u);
  CHECK_EQ(report.applied, 10u);
  CHECK_EQ(report.indirect_resolved, 1u);

  CHECK(main_pool.exists("/a.txt"));
  CHECK_EQ(main_pool.fileMode("/a.txt"), 0600u);
  CHECK_EQ(main_pool.fileUid("/a.txt"), 1000u);
  CHECK_EQ(main_pool.fileGid("/a.txt"), 2000u);
  CHECK_EQ(main_pool.fileSize("/a.txt"), 128u);
  const std::vector<uint8_t> a_content = main_pool.readFile("/a.txt");
  CHECK_EQ(a_content.size(), 128u);
  CHECK_EQ(static_cast<int>(a_content[0]), 'h');
  CHECK_EQ(static_cast<int>(a_content[4]), 'o');
  CHECK_EQ(a_content[5], 0u);
  CHECK_EQ(a_content[63], 0u);
  for (size_t i = 0; i < 64; ++i) {
    CHECK_EQ(a_content[64 + i], big[i]);
  }

  CHECK(main_pool.exists("/c.txt"));
  CHECK_EQ(main_pool.readFile("/c.txt"), medium);
  CHECK(!main_pool.exists("/b.txt"));
  CHECK(!main_pool.exists("/d.txt"));
  CHECK_EQ(main_pool.fileCount(), 2u);
}

// ---------------------------------------------------------------------------
// 2. SLOG chain tail half-write: exact truncation and extent reuse.
// ---------------------------------------------------------------------------
void test_torn_tail_truncation() {
  TornTailDevice device(32ULL * kBs, /*target_block=*/3, /*prefix=*/2048);
  MemoryDataStore data_store;
  ZilConfig config;
  SimulatedFileSystem main_pool;

  {
    ZilLog log(device, &data_store, config);
    CHECK(log.recover().records.empty());

    // Batch A -> lwb block 1.
    log.append(makeCreate(1, 1, "/a"));
    log.append(makeWrite(1, 1, "/a", 0, bytesOf("A-data")));
    log.flush();

    // Batch B -> lwb block 2.
    log.append(makeCreate(1, 2, "/b"));
    log.append(makeWrite(1, 2, "/b", 0, bytesOf("B-data")));
    log.flush();

    // Batch C -> lwb block 3, whose write is torn by power loss.
    log.append(makeCreate(2, 3, "/c"));
    log.append(makeWrite(2, 3, "/c", 0, bytesOf("C-data")));
    log.close();
  }
  CHECK(device.tornFired());

  // Reopen and recover: block 3 fails ECK magic / CRC; truncate exactly it.
  ZilLog repaired(device, &data_store, config);
  RecoveryReport recovery = repaired.recover();
  CHECK(recovery.truncated);
  CHECK_EQ(recovery.truncated_at, 3u);
  CHECK_EQ(static_cast<int>(recovery.scan.fault),
           static_cast<int>(ChainFault::BadMagic));
  CHECK_EQ(recovery.scan.blocks.size(), 2u);
  CHECK_EQ(recovery.records.size(), 4u);
  CHECK_EQ(recovery.scan.blocks[0].eck.zl_seq, 1u);
  CHECK_EQ(recovery.scan.blocks[1].eck.zl_seq, 2u);

  // The report's scan is the pre-truncation diagnostic; re-scan to observe the
  // repaired terminal chain persisted by recover().
  const ChainScan repaired_scan = repaired.scan();
  CHECK_EQ(repaired_scan.fault, ChainFault::None);
  CHECK(repaired_scan.terminal);
  CHECK_EQ(repaired_scan.blocks.size(), 2u);
  CHECK_EQ(repaired_scan.blocks[1].eck.next_addr, kInvalidAddr);

  Replayer replayer(main_pool, &data_store);
  const ReplayReport first = replayer.replay(recovery.records, 0);
  CHECK_EQ(first.applied, 4u);
  CHECK(main_pool.exists("/a"));
  CHECK(main_pool.exists("/b"));
  CHECK(!main_pool.exists("/c"));  // torn tail records are gone
  CHECK_EQ(main_pool.readFile("/a"), bytesOf("A-data"));
  CHECK_EQ(main_pool.readFile("/b"), bytesOf("B-data"));

  // New work appends onto the adopted block 2; flush links the recycled
  // address 3, then block 3 is fully rewritten with batch E.
  repaired.append(makeCreate(2, 4, "/d"));
  repaired.append(makeWrite(2, 4, "/d", 0, bytesOf("D-data")));
  repaired.flush();
  repaired.append(makeCreate(3, 5, "/e"));
  repaired.append(makeWrite(3, 5, "/e", 0, bytesOf("E-data")));
  repaired.close();

  // Reopen again: chain is clean, seq 1..3 contiguous, tear fully healed.
  ZilLog reopened(device, &data_store, config);
  RecoveryReport second = reopened.recover();
  CHECK(!second.truncated);
  CHECK_EQ(second.scan.blocks.size(), 3u);
  CHECK_EQ(second.scan.blocks[0].eck.zl_seq, 1u);
  CHECK_EQ(second.scan.blocks[1].eck.zl_seq, 2u);
  CHECK_EQ(second.scan.blocks[2].eck.zl_seq, 3u);
  CHECK(second.scan.terminal);

  Replayer replayer2(main_pool, &data_store);
  const ReplayReport replay = replayer2.replay(second.records, 0);
  CHECK_EQ(replay.seen, 8u);
  CHECK_EQ(replay.applied, 8u);
  CHECK(main_pool.exists("/d"));
  CHECK(main_pool.exists("/e"));
  CHECK(!main_pool.exists("/c"));
  CHECK_EQ(main_pool.readFile("/d"), bytesOf("D-data"));
  CHECK_EQ(main_pool.readFile("/e"), bytesOf("E-data"));

  const BlockCheck healed =
      checkLogBlock(config, device, 3, 3, second.scan.generation);
  CHECK_EQ(static_cast<int>(healed.fault),
           static_cast<int>(ChainFault::None));
  CHECK_EQ(healed.block.eck.magic, kEckMagic);
}

// ---------------------------------------------------------------------------
// 3. Stale previous-generation residual block reached via a pre-allocated
//    next pointer is detected and precisely truncated.
// ---------------------------------------------------------------------------
void test_stale_generation_residue() {
  MemoryBlockDevice device(32ULL * kBs);
  ZilConfig config;

  // Current generation (2): good block at addr 1, seq 1, next -> addr 9.
  EncodeBlockInput current_input;
  current_input.addr = 1;
  current_input.generation = 2;
  current_input.zl_seq = 1;
  current_input.next_addr = 9;
  current_input.records.push_back(makeCreate(5, 10, "/gen2/good"));
  const std::vector<uint8_t> current_block = encodeLogBlock(config, current_input);
  device.writeBytes(1ULL * kBs, current_block.data(), current_block.size());

  // Stale generation-1 residue at addr 9: checksum-valid and even carrying the
  // expected seq 2, but its generation tag is old.
  EncodeBlockInput stale_input;
  stale_input.addr = 9;
  stale_input.generation = 1;
  stale_input.zl_seq = 2;
  stale_input.next_addr = kInvalidAddr;
  stale_input.records.push_back(makeCreate(1, 99, "/gen1/stale-should-not-replay"));
  const std::vector<uint8_t> stale_block = encodeLogBlock(config, stale_input);
  device.writeBytes(9ULL * kBs, stale_block.data(), stale_block.size());

  AnchorInfo anchor;
  anchor.generation = 2;
  anchor.head_addr = 1;
  anchor.tail_addr = 1;
  anchor.head_seq = 1;
  anchor.next_rec_seq = 100;
  const std::vector<uint8_t> anchor_block = encodeAnchorBlock(config, anchor);
  device.writeBytes(kAnchorBlockAddr * kBs, anchor_block.data(),
                    anchor_block.size());

  ZilLog log(device, nullptr, config);
  const ChainScan scan = log.scan();
  CHECK_EQ(scan.blocks.size(), 1u);
  CHECK_EQ(static_cast<int>(scan.fault),
           static_cast<int>(ChainFault::GenerationMismatch));
  CHECK_EQ(scan.fault_addr, 9u);

  RecoveryReport recovery = log.recover();
  CHECK(recovery.truncated);
  CHECK_EQ(recovery.truncated_at, 9u);
  CHECK_EQ(recovery.records.size(), 1u);
  CHECK_EQ(recovery.records[0].path, "/gen2/good");

  SimulatedFileSystem main_pool;
  Replayer replayer(main_pool, nullptr);
  const ReplayReport report = replayer.replay(recovery.records, 0);
  CHECK_EQ(report.applied, 1u);
  CHECK(main_pool.exists("/gen2/good"));
  CHECK(!main_pool.exists("/gen1/stale-should-not-replay"));

  // Repaired chain is a clean single terminal block; appends work.
  ZilLog repaired(device, nullptr, config);
  RecoveryReport second = repaired.recover();
  CHECK(!second.truncated);
  CHECK_EQ(second.scan.blocks.size(), 1u);
  CHECK(second.scan.terminal);
  CHECK_EQ(second.scan.blocks[0].eck.next_addr, kInvalidAddr);

  repaired.append(makeWrite(6, 10, "/gen2/good", 0, bytesOf("ok")));
  repaired.close();

  ZilLog reopened(device, nullptr, config);
  RecoveryReport third = reopened.recover();
  CHECK(!third.truncated);
  CHECK_EQ(third.scan.blocks.size(), 1u);
  CHECK_EQ(third.records.size(), 2u);
  Replayer replayer2(main_pool, nullptr);
  replayer2.replay(third.records, 0);
  CHECK_EQ(main_pool.readFile("/gen2/good"), bytesOf("ok"));

  // The stale residue still sits at addr 9 but is permanently unreachable.
  const BlockCheck residue = checkLogBlock(config, device, 9, 2, 2);
  CHECK_EQ(static_cast<int>(residue.fault),
           static_cast<int>(ChainFault::GenerationMismatch));
}

// ---------------------------------------------------------------------------
// 4. Checksum / seq validation catches a corrupted block and truncates.
// ---------------------------------------------------------------------------
void test_checksum_corruption_truncation() {
  MemoryBlockDevice device(32ULL * kBs);
  MemoryDataStore data_store;
  ZilConfig config;

  {
    ZilLog log(device, &data_store, config);
    log.append(makeCreate(1, 1, "/ok1"));
    log.append(makeWrite(1, 1, "/ok1", 0, bytesOf("x")));
    log.flush();
    log.append(makeCreate(1, 2, "/bad2"));
    log.append(makeWrite(1, 2, "/bad2", 0, bytesOf("y")));
    log.close();
  }

  const uint64_t corrupt_offset = 2ULL * kBs + 200;
  const uint8_t original = device.storage()[static_cast<size_t>(corrupt_offset)];
  device.setByte(corrupt_offset,
                 static_cast<uint8_t>(static_cast<unsigned>(original) ^ 0xFFu));

  ZilLog log(device, &data_store, config);
  RecoveryReport recovery = log.recover();
  CHECK(recovery.truncated);
  CHECK_EQ(recovery.truncated_at, 2u);
  CHECK_EQ(static_cast<int>(recovery.scan.fault),
           static_cast<int>(ChainFault::BadChecksum));
  CHECK_EQ(recovery.scan.blocks.size(), 1u);
  CHECK_EQ(recovery.records.size(), 2u);

  SimulatedFileSystem main_pool;
  Replayer replayer(main_pool, &data_store);
  replayer.replay(recovery.records, 0);
  CHECK(main_pool.exists("/ok1"));
  CHECK(!main_pool.exists("/bad2"));

  ZilLog reopened(device, &data_store, config);
  RecoveryReport again = reopened.recover();
  CHECK(!again.truncated);
  CHECK_EQ(again.scan.blocks.size(), 1u);
}

// ---------------------------------------------------------------------------
// 5. Partial TXG already synced to main pool: reclaim prefix, then incremental
//    replay of txg > synced_txg after a simulated crash.
// ---------------------------------------------------------------------------
void test_partial_txg_reclaim_incremental() {
  MemoryBlockDevice slog(64ULL * kBs);
  MemoryDataStore data_store;
  SimulatedFileSystem main_pool;  // persists across the simulated crash
  ZilConfig config;
  config.inline_max_bytes = 128;

  ZilEngine engine(slog, data_store, main_pool, config);
  CHECK(engine.openAndRecover().records.empty());

  engine.setCurrentTxg(1);
  engine.createFile("/p1.txt", 0644u);
  engine.writeFile("/p1.txt", 0, bytesOf("txg1-payload"));
  engine.commit();

  engine.setCurrentTxg(2);
  engine.createFile("/p2.txt", 0644u);
  engine.writeFile("/p2.txt", 0, bytesOf("txg2-payload-longer"));
  engine.commit();

  // Main pool successfully syncs TXG 1..2; the log prefix is recycled.
  const ReplayReport sync = engine.syncMainPool(2, true);
  CHECK_EQ(sync.applied, 4u);
  CHECK_EQ(engine.syncedTxg(), 2u);
  CHECK(main_pool.exists("/p1.txt"));
  CHECK(main_pool.exists("/p2.txt"));
  CHECK_EQ(main_pool.readFile("/p1.txt"), bytesOf("txg1-payload"));
  CHECK(engine.log().scan().blocks.empty());

  // TXG 3 work after the watermark, including a large indirect write.
  engine.setCurrentTxg(3);
  engine.createFile("/p3.bin", 0600u);
  const std::vector<uint8_t> big = patternBytes(2048, 0x33);
  engine.writeFile("/p3.bin", 0, big);
  engine.commit();

  // Simulated crash: brand-new log handle over the same durable devices.
  ZilLog crash_log(slog, &data_store, config);
  RecoveryReport recovery = crash_log.recover();
  CHECK_EQ(recovery.records.size(), 2u);
  CHECK_EQ(recovery.records[0].txg, 3u);
  CHECK_EQ(recovery.records[1].txg, 3u);
  CHECK_EQ(recovery.records[1].write_route, WriteRoute::WR_INDIRECT);

  Replayer replayer(main_pool, &data_store);
  const ReplayReport replay = replayer.replay(recovery.records, 2);
  CHECK_EQ(replay.skipped_synced, 0u);
  CHECK_EQ(replay.applied, 2u);
  CHECK_EQ(replay.indirect_resolved, 1u);

  CHECK(main_pool.exists("/p3.bin"));
  CHECK_EQ(main_pool.fileMode("/p3.bin"), 0600u);
  CHECK_EQ(main_pool.readFile("/p3.bin"), big);
  // Previously synced TXG state remains in the main pool.
  CHECK_EQ(main_pool.readFile("/p1.txt"), bytesOf("txg1-payload"));
  CHECK_EQ(main_pool.readFile("/p2.txt"), bytesOf("txg2-payload-longer"));
  CHECK_EQ(main_pool.fileCount(), 3u);
}

// ---------------------------------------------------------------------------
// 6. Crash before reclaim: recovery filters txg <= synced_txg and replays only
//    the pending suffix.
// ---------------------------------------------------------------------------
void test_replay_filters_synced_prefix() {
  MemoryBlockDevice slog(64ULL * kBs);
  MemoryDataStore data_store;
  SimulatedFileSystem main_pool;
  ZilConfig config;

  ZilEngine engine(slog, data_store, main_pool, config);
  engine.openAndRecover();

  engine.setCurrentTxg(1);
  engine.createFile("/f1");
  engine.writeFile("/f1", 0, bytesOf("one"));
  engine.commit();

  engine.setCurrentTxg(2);
  engine.createFile("/f2");
  engine.writeFile("/f2", 0, bytesOf("two"));
  engine.commit();

  engine.setCurrentTxg(3);
  engine.createFile("/f3");
  engine.writeFile("/f3", 0, bytesOf("three"));
  engine.commit();

  // Main pool reaches synced_txg=2; log is deliberately not reclaimed.
  const ReplayReport sync = engine.syncMainPool(2, false);
  CHECK_EQ(sync.applied, 4u);
  CHECK_EQ(engine.log().durableRecords().size(), 6u);

  ZilLog crash_log(slog, &data_store, config);
  RecoveryReport recovery = crash_log.recover();
  Replayer replayer(main_pool, &data_store);
  const ReplayReport replay = replayer.replay(recovery.records, 2);
  CHECK_EQ(replay.seen, 6u);
  CHECK_EQ(replay.skipped_synced, 4u);
  CHECK_EQ(replay.applied, 2u);

  CHECK(main_pool.exists("/f1"));
  CHECK(main_pool.exists("/f2"));
  CHECK(main_pool.exists("/f3"));
  CHECK_EQ(main_pool.readFile("/f3"), bytesOf("three"));
  CHECK_EQ(main_pool.fileCount(), 3u);
}

// ---------------------------------------------------------------------------
// 7. Idempotent replay: repeated replay (same replayer dedup and fresh
//    replayer / fresh pool) converges to identical state.
// ---------------------------------------------------------------------------
void test_idempotent_replay() {
  MemoryBlockDevice slog(64ULL * kBs);
  MemoryDataStore data_store;
  SimulatedFileSystem main_pool;
  ZilConfig config;
  config.inline_max_bytes = 128;

  ZilEngine engine(slog, data_store, main_pool, config);
  engine.openAndRecover();
  engine.setCurrentTxg(7);

  engine.createFile("/idem-a", 0644u);
  engine.writeFile("/idem-a", 0, std::vector<uint8_t>{1, 2, 3, 4, 5});
  const std::vector<uint8_t> big(2000, 0x5A);
  engine.writeFile("/idem-a", 10, big);  // INDIRECT
  engine.truncateFile("/idem-a", 100);

  engine.createFile("/idem-b", 0644u);
  engine.renamePath("/idem-b", "/idem-c");

  engine.createFile("/idem-gone", 0644u);
  engine.unlinkPath("/idem-gone");

  FileAttrs attrs;
  attrs.valid_mask = kAttrMode | kAttrSize;
  attrs.mode = 0755u;
  attrs.size = 42;
  engine.setAttributes("/idem-a", attrs);

  engine.commit();
  engine.log().close();

  const std::vector<ItxRecord> records = engine.log().durableRecords();
  CHECK_EQ(records.size(), 9u);

  Replayer replayer1(main_pool, &data_store);
  const ReplayReport first = replayer1.replay(records, 0);
  CHECK_EQ(first.applied, 9u);
  CHECK_EQ(first.indirect_resolved, 1u);
  const uint64_t checksum_once = main_pool.stateChecksum();

  // Same replayer: every record is deduplicated by (txg, rec_seq).
  const ReplayReport second = replayer1.replay(records, 0);
  CHECK_EQ(second.applied, 0u);
  CHECK_EQ(second.dedup_skipped, 9u);
  CHECK_EQ(main_pool.stateChecksum(), checksum_once);

  // Fresh replayer over the same pool: idempotent FS operations converge.
  Replayer replayer2(main_pool, &data_store);
  const ReplayReport third = replayer2.replay(records, 0);
  CHECK_EQ(third.applied, 9u);
  CHECK_EQ(main_pool.stateChecksum(), checksum_once);

  // Fresh main pool replayed from the same log reaches the same canonical
  // state (deterministic object ids embedded in the records).
  SimulatedFileSystem fresh_pool;
  Replayer replayer3(fresh_pool, &data_store);
  const ReplayReport fourth = replayer3.replay(records, 0);
  CHECK_EQ(fourth.applied, 9u);
  CHECK_EQ(fresh_pool.stateChecksum(), checksum_once);

  // Crash-style reopen + replay of the recovered chain onto fresh_pool again.
  ZilLog reopen(slog, &data_store, config);
  const RecoveryReport recovery = reopen.recover();
  Replayer replayer4(fresh_pool, &data_store);
  const ReplayReport fifth = replayer4.replay(recovery.records, 0);
  CHECK_EQ(fifth.applied, 9u);
  CHECK_EQ(fresh_pool.stateChecksum(), checksum_once);

  // Final semantic state of /idem-a after write/truncate/setattr sequence.
  CHECK_EQ(main_pool.fileMode("/idem-a"), 0755u);
  CHECK_EQ(main_pool.fileSize("/idem-a"), 42u);
  const std::vector<uint8_t> content = main_pool.readFile("/idem-a");
  CHECK_EQ(content.size(), 42u);
  CHECK_EQ(content[0], 1u);
  CHECK_EQ(content[4], 5u);
  CHECK_EQ(content[5], 0u);
  CHECK_EQ(content[10], 0x5Au);
  CHECK_EQ(content[41], 0x5Au);

  CHECK(main_pool.exists("/idem-c"));
  CHECK(!main_pool.exists("/idem-b"));
  CHECK(!main_pool.exists("/idem-gone"));
  CHECK_EQ(main_pool.fileCount(), 2u);
  CHECK_EQ(fresh_pool.fileCount(), 2u);
}

// ---------------------------------------------------------------------------
// 8. Automatic lwb rollover when a block fills, with a non-default geometry;
//    every rolled block keeps contiguous zl_seq and replays in order.
// ---------------------------------------------------------------------------
void test_auto_rollover_custom_block_size() {
  constexpr uint32_t small_bs = 1024;
  MemoryBlockDevice device(64ULL * small_bs);
  ZilConfig config;
  config.block_size = small_bs;  // record area capacity is only 832 bytes

  constexpr int kFiles = 30;
  {
    ZilLog log(device, nullptr, config);
    CHECK(log.recover().records.empty());
    for (int i = 0; i < kFiles; ++i) {
      const std::string path = "/f" + std::to_string(i);
      std::vector<uint8_t> payload(20);
      for (size_t j = 0; j < payload.size(); ++j) {
        payload[j] = static_cast<uint8_t>(static_cast<unsigned>(i) + j);
      }
      log.append(makeCreate(1, static_cast<uint64_t>(100 + i), path));
      log.append(makeWrite(1, static_cast<uint64_t>(100 + i), path, 0,
                           std::move(payload)));
    }
    log.close();  // final block sealed terminal; earlier blocks auto-rolled
  }

  ZilLog reopened(device, nullptr, config);
  RecoveryReport recovery = reopened.recover();
  CHECK(!recovery.truncated);
  CHECK_EQ(recovery.records.size(), static_cast<size_t>(2 * kFiles));
  CHECK(recovery.scan.blocks.size() >= 3u);
  CHECK(recovery.scan.terminal);
  for (size_t i = 0; i < recovery.scan.blocks.size(); ++i) {
    CHECK_EQ(recovery.scan.blocks[i].eck.zl_seq, static_cast<uint64_t>(i + 1));
    if (i + 1 < recovery.scan.blocks.size()) {
      CHECK_EQ(recovery.scan.blocks[i].eck.next_addr,
               recovery.scan.blocks[i + 1].addr);
    } else {
      CHECK_EQ(recovery.scan.blocks[i].eck.next_addr, kInvalidAddr);
    }
  }

  SimulatedFileSystem main_pool;
  Replayer replayer(main_pool, nullptr);
  const ReplayReport report = replayer.replay(recovery.records, 0);
  CHECK_EQ(report.applied, static_cast<uint64_t>(2 * kFiles));
  for (int i = 0; i < kFiles; ++i) {
    const std::string path = "/f" + std::to_string(i);
    std::vector<uint8_t> expected(20);
    for (size_t j = 0; j < expected.size(); ++j) {
      expected[j] = static_cast<uint8_t>(static_cast<unsigned>(i) + j);
    }
    CHECK(main_pool.exists(path));
    CHECK_EQ(main_pool.readFile(path), expected);
  }
}

struct TestCase {
  const char* name;
  void (*function)();
};

}  // namespace

int main() {
  const TestCase tests[] = {
      {"mixed_copied_indirect", test_mixed_copied_indirect},
      {"torn_tail_truncation", test_torn_tail_truncation},
      {"stale_generation_residue", test_stale_generation_residue},
      {"checksum_corruption_truncation", test_checksum_corruption_truncation},
      {"partial_txg_reclaim_incremental", test_partial_txg_reclaim_incremental},
      {"replay_filters_synced_prefix", test_replay_filters_synced_prefix},
      {"idempotent_replay", test_idempotent_replay},
      {"auto_rollover_custom_block_size", test_auto_rollover_custom_block_size},
  };

  int passed = 0;
  for (const TestCase& test : tests) {
    const int failures_before = zil_test::g_failures;
    try {
      test.function();
    } catch (const std::exception& error) {
      ++zil_test::g_failures;
      std::cerr << "[FATAL] " << test.name << " threw: " << error.what() << "\n";
    }
    if (zil_test::g_failures == failures_before) {
      std::cout << "[PASS] " << test.name << "\n";
      ++passed;
    } else {
      std::cerr << "[FAIL] " << test.name << "\n";
    }
  }

  const int total = static_cast<int>(sizeof(tests) / sizeof(tests[0]));
  std::cout << "zil_tests: " << passed << "/" << total << " suites passed; "
            << zil_test::g_checks << " assertions; " << zil_test::g_failures
            << " failures\n";
  return zil_test::g_failures == 0 ? 0 : 1;
}
