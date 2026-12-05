// Minimal end-to-end embedding example: mixed WR_COPIED/WR_INDIRECT commits,
// main-pool TXG sync with reclaim, simulated crash and incremental +
// idempotent replay. Build target: zil_quickstart.

#include <zil/zil.hpp>

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using namespace zil;

namespace {

std::vector<uint8_t> asBytes(const std::string& text) {
  return std::vector<uint8_t>(text.data(), text.data() + text.size());
}

}  // namespace

int main() {
  const uint32_t block_size = kDefaultBlockSize;
  MemoryBlockDevice slog(64ULL * block_size);
  MemoryDataStore indirect_store;
  SimulatedFileSystem main_pool;

  ZilConfig config;
  config.inline_max_bytes = 64;  // writes <= 64B are WR_COPIED

  ZilEngine engine(slog, indirect_store, main_pool, config);
  engine.openAndRecover();

  // TXG 1: one small inline write and one large indirect write.
  engine.setCurrentTxg(1);
  engine.createFile("/app/data.bin", 0644u);
  engine.writeFile("/app/data.bin", 0, asBytes("small-inline-record"));
  std::vector<uint8_t> large_payload(4096, 0x7Eu);
  engine.writeFile("/app/data.bin", 128, large_payload);
  engine.commit();

  // Main pool syncs TXG 1; the ZIL prefix is applied and recycled.
  const ReplayReport sync = engine.syncMainPool(1, true);
  std::cout << "TXG1 synced: applied=" << sync.applied << "\n";

  // TXG 2: a later synchronous operation.
  engine.setCurrentTxg(2);
  engine.createFile("/app/note.txt", 0644u);
  engine.writeFile("/app/note.txt", 0, asBytes("after-watermark"));
  engine.commit();

  // Simulate a crash and reopen the SLOG with synced_txg == 1.
  ZilLog reopened(slog, &indirect_store, config);
  const RecoveryReport recovery = reopened.recover();
  Replayer replayer(main_pool, &indirect_store);
  const ReplayReport pending = replayer.replay(recovery.records, 1);

  // Replaying the same pending log again with a fresh replayer is idempotent.
  Replayer replayer_again(main_pool, &indirect_store);
  const ReplayReport again = replayer_again.replay(recovery.records, 1);

  const bool ok = main_pool.exists("/app/data.bin") &&
                  main_pool.exists("/app/note.txt") &&
                  main_pool.readFile("/app/note.txt") ==
                      asBytes("after-watermark") &&
                  pending.applied == 2 && again.applied == 2;

  std::cout << "recovery: truncated=" << recovery.truncated
            << " pending_applied=" << pending.applied
            << " indirect=" << pending.indirect_resolved
            << " repeat_applied=" << again.applied << "\n";
  std::cout << (ok ? "zil quickstart OK\n" : "zil quickstart FAILED\n");
  return ok ? 0 : 1;
}
