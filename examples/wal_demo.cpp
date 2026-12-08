// End-to-end demonstration of the atomwal atomic WriteBatch WAL kernel.
//
// Usage: wal_demo [log_path]
//
// 1. Write four multi-key batches whose payloads span several 4 KiB blocks.
// 2. Recover from the file: all four batches replay atomically.
// 3. Simulate a power-loss tear inside batch 4.
// 4. Recover again: batch 4 is dropped and the log truncates to the
//    boundary after batch 3; the KV state matches the prefix only.

#include "atomwal/atomwal.hpp"

#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace atomwal;

namespace {

WriteBatch make_demo_batch(std::uint64_t batch_id) {
  WriteBatch batch;
  for (std::uint32_t key_index = 0; key_index < 12; ++key_index) {
    const std::string key = "account:" + std::to_string(batch_id) + ":" +
                            std::to_string(key_index);
    const std::uint32_t value_len = 3000u + key_index * 120u;
    const char fill = static_cast<char>('A' + (batch_id + key_index) % 26);
    batch.put(key, std::string(value_len, fill));
  }
  batch.erase("account:" + std::to_string(batch_id) + ":11");
  return batch;
}

int fail_demo(const char* message) {
  std::fprintf(stderr, "wal_demo: %s\n", message);
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string path = argc > 1 ? argv[1] : "atomwal-demo.log";
  std::error_code ec;
  std::filesystem::remove(path, ec);

  std::vector<WriteBatch> batches;
  for (std::uint64_t id = 1; id <= 4; ++id) {
    batches.push_back(make_demo_batch(id));
  }

  {
    PosixFileStorage file;
    if (!PosixFileStorage::open(path, file, /*create=*/true).ok()) {
      return fail_demo("cannot create WAL file");
    }
    PosixFileStorage::fsync_parent_directory(path);
    WalWriter writer(file, 1, /*sync_each_batch=*/true);
    for (const WriteBatch& batch : batches) {
      Status status = writer.append_batch(batch);
      if (!status.ok()) {
        return fail_demo(wal_error_message(status.code).data());
      }
    }
    std::printf("[write] 4 atomic batches appended, log size=%llu bytes\n",
                static_cast<unsigned long long>(file.size()));
  }

  {
    KvStore store;
    RecoveryReport report = recover_file(path, store);
    if (!report.io_status.ok() || !report.clean_eof || report.batches_replayed != 4) {
      return fail_demo("clean recovery did not replay all four batches");
    }
    std::printf("[recover] clean replay: %llu batches, %llu entries, %zu keys\n",
                static_cast<unsigned long long>(report.batches_replayed),
                static_cast<unsigned long long>(report.entries_replayed),
                store.key_count());
  }

  const std::uint64_t original_size = std::filesystem::file_size(path, ec);
  const std::uint64_t tear_size = original_size - 12000;
  if (::truncate(path.c_str(), static_cast<off_t>(tear_size)) != 0) {
    return fail_demo("cannot simulate tear via truncate");
  }
  std::printf("[crash] simulated power-loss tear: %llu -> %llu bytes\n",
              static_cast<unsigned long long>(original_size),
              static_cast<unsigned long long>(tear_size));

  {
    KvStore store;
    RecoveryReport report = recover_file(path, store);
    if (!report.io_status.ok() || !report.corruption_detected || !report.truncated) {
      return fail_demo("torn log was not detected/truncated");
    }
    if (report.batches_replayed != 3) {
      return fail_demo("recovery replayed a non-prefix number of batches");
    }
    if (std::filesystem::file_size(path, ec) != report.last_good_offset) {
      return fail_demo("log file size does not match last good boundary");
    }
    std::printf("[recover] strict rollback: corruption=%s at offset=%llu, "
                "truncated=%llu bytes, replayed=%llu batches, keys=%zu\n",
                wal_error_message(report.corruption).data(),
                static_cast<unsigned long long>(report.bad_record_offset),
                static_cast<unsigned long long>(report.truncated_bytes),
                static_cast<unsigned long long>(report.batches_replayed),
                store.key_count());

    std::string value;
    if (store.get("account:4:0", value)) {
      return fail_demo("rolled-back batch 4 leaked into state machine");
    }
    if (!store.get("account:3:0", value)) {
      return fail_demo("intact batch 3 was not replayed");
    }
    if (store.get("account:3:11", value)) {
      return fail_demo("delete entry of intact batch was not applied");
    }
  }

  std::printf("WAL_DEMO_OK: atomic batch semantics and strict truncation verified\n");
  return 0;
}
