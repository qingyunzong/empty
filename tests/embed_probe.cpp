// Compile-and-run probe for constrained embedded toolchains. Build with:
//   g++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Werror
//       -Iinclude tests/embed_probe.cpp -o embed_probe
// It exercises the full codec/writer/recovery path without C++ exceptions or
// RTTI (the core kernel has no throwing failure paths).

#include "atomwal/atomwal.hpp"

#include <cstdint>
#include <cstdio>
#include <string>

using namespace atomwal;

namespace {

class CountSink final : public BatchSink {
public:
  bool apply_batch(std::uint64_t, const WriteBatch&) override {
    ++batch_count;
    return true;
  }
  std::uint64_t batch_count = 0;
};

class Tee final : public BatchSink {
public:
  Tee(BatchSink& first, BatchSink& second) : first_(first), second_(second) {}
  bool apply_batch(std::uint64_t batch_id, const WriteBatch& batch) override {
    return first_.apply_batch(batch_id, batch) && second_.apply_batch(batch_id, batch);
  }

private:
  BatchSink& first_;
  BatchSink& second_;
};

}  // namespace

int main() {
  MemoryStorage media;
  WalWriter writer(media, /*next_batch_id=*/1, /*sync_each_batch=*/false);

  WriteBatch batch;
  batch.put("device:temp", "21.5");
  batch.put("device:log", std::string(4096, 'L'));
  batch.erase("device:stale");
  if (!writer.append_batch(batch).ok()) {
    std::printf("embed probe: append failed\n");
    return 1;
  }

  // A 10-byte tear inside the only record must roll back to offset 0 and
  // replay nothing.
  const std::vector<std::uint8_t> good = media.image();
  MemoryStorage torn(fault::torn_prefix(good, good.size() - 10));
  KvStore torn_store;
  RecoveryReport torn_report = recover_log(torn, torn_store);
  if (!torn_report.corruption_detected || torn_report.batches_replayed != 0 ||
      torn.size() != 0 || torn_store.key_count() != 0) {
    std::printf("embed probe: torn recovery contract violated\n");
    return 2;
  }

  // The intact log replays the single whole batch into the state machine.
  CountSink counter;
  KvStore store;
  Tee tee(counter, store);
  RecoveryReport report = recover_log(media, tee);
  if (!report.io_status.ok() || !report.clean_eof || report.batches_replayed != 1 ||
      counter.batch_count != 1) {
    std::printf("embed probe: clean recovery contract violated\n");
    return 3;
  }
  std::string value;
  if (!store.get("device:temp", value) || value != "21.5") {
    std::printf("embed probe: state mismatch for device:temp\n");
    return 4;
  }
  if (!store.get("device:log", value) || value.size() != 4096) {
    std::printf("embed probe: state mismatch for device:log\n");
    return 5;
  }
  if (store.get("device:stale", value)) {
    std::printf("embed probe: deleted key leaked\n");
    return 6;
  }

  std::printf("EMBED_PROBE_OK (crc32c='%08x', records=%llu, keys=%zu)\n",
              crc32c("atomwal", 7),
              static_cast<unsigned long long>(report.batches_replayed),
              store.key_count());
  return 0;
}
