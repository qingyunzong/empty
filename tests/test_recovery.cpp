#include "atomwal/atomwal.hpp"
#include "mini_test.hpp"
#include "synth.hpp"

#include <sys/stat.h>

#include <cstdint>
#include <string>
#include <vector>

using namespace atomwal;
using atomwal::test::make_synth_batch;
using atomwal::test::RecordingSink;
using atomwal::test::TeeSink;

namespace {

void test_memory_happy_path_and_oracle() {
  MemoryStorage media;
  WalWriter writer(media, 1, /*sync_each_batch=*/false);
  std::vector<WriteBatch> batches;
  for (std::uint64_t id = 1; id <= 5; ++id) {
    WriteBatch batch = make_synth_batch(id, 12, 256, 0x77);
    batches.push_back(batch);
    std::uint64_t assigned = 0;
    AW_CHECK(writer.append_batch(batch, &assigned).ok());
    AW_CHECK_EQ(assigned, id);
  }

  RecordingSink recorder;
  KvStore store;
  TeeSink tee{&recorder, &store};
  RecoveryReport report = recover_log(media, tee);
  AW_CHECK(report.io_status.ok());
  AW_CHECK(report.clean_eof);
  AW_CHECK(!report.corruption_detected);
  AW_CHECK_EQ(report.batches_replayed, 5ull);
  AW_CHECK_EQ(report.entries_replayed, 60ull);
  AW_CHECK_EQ(report.last_batch_id, 5ull);
  AW_CHECK_EQ(recorder.batches.size(), 5u);
  AW_CHECK(store.snapshot() == atomwal::test::oracle_prefix(batches, 5));
  AW_CHECK_EQ(store.applied_batches(), 5ull);
}

void test_file_reopen_replays_and_continues() {
  const std::string dir = atomwal::test::test_work_dir();
  const std::string path = dir + "/recovery-file.log";
  ::unlink(path.c_str());

  const std::vector<WriteBatch> batches = {
      make_synth_batch(1, 4, 100, 0x11),
      make_synth_batch(2, 6, 400, 0x22),
      make_synth_batch(3, 2, 50, 0x33),
  };

  {
    PosixFileStorage file;
    AW_CHECK(PosixFileStorage::open(path, file, /*create=*/true).ok());
    AW_CHECK(PosixFileStorage::fsync_parent_directory(path).ok());
    WalWriter writer(file, 1, true);
    for (const WriteBatch& batch : batches) {
      AW_CHECK(writer.append_batch(batch).ok());
    }
    AW_CHECK(file.sync().ok());
  }

  // Reopen and recover from disk.
  {
    PosixFileStorage file;
    AW_CHECK(PosixFileStorage::open(path, file, /*create=*/false).ok());
    RecordingSink recorder;
    KvStore store;
    TeeSink tee{&recorder, &store};
    RecoveryReport report = recover_log(file, tee);
    AW_CHECK(report.io_status.ok());
    AW_CHECK(report.clean_eof);
    AW_CHECK_EQ(report.batches_replayed, 3ull);
    AW_CHECK(store.snapshot() == atomwal::test::oracle_prefix(batches, 3));

    // Continue appending after recovery with the next id.
    WalWriter writer(file, report.last_batch_id + 1, true);
    WriteBatch followup = make_synth_batch(4, 3, 70, 0x44);
    AW_CHECK(writer.append_batch(followup).ok());
  }

  // Second reopen sees all four batches in order.
  {
    KvStore store;
    RecoveryReport report = recover_file(path, store);
    AW_CHECK(report.io_status.ok());
    AW_CHECK(report.clean_eof);
    AW_CHECK_EQ(report.batches_replayed, 4ull);
    std::vector<WriteBatch> all = batches;
    all.push_back(make_synth_batch(4, 3, 70, 0x44));
    AW_CHECK(store.snapshot() == atomwal::test::oracle_prefix(all, 4));
  }

  ::unlink(path.c_str());
}

void test_recovery_is_idempotent_after_truncation() {
  MemoryStorage media;
  WalWriter writer(media, 1, false);
  for (std::uint64_t id = 1; id <= 4; ++id) {
    AW_CHECK(writer.append_batch(make_synth_batch(id, 5, 120, 0x55)).ok());
  }
  const std::uint64_t good_size = media.size();

  // Simulate a torn tail: chop 37 bytes off the end (inside batch 4).
  std::vector<std::uint8_t> torn = atomwal::fault::torn_prefix(media.image(),
                                                               good_size - 37);
  media.load_image(std::move(torn));

  KvStore first;
  RecoveryReport r1 = recover_log(media, first);
  AW_CHECK(r1.corruption_detected);
  AW_CHECK(r1.truncated);
  AW_CHECK_EQ(media.size(), r1.last_good_offset);
  AW_CHECK(r1.batches_replayed <= 3);
  const std::map<std::string, std::string> state_after_first = first.snapshot();

  // Running recovery again on the truncated log replays the intact prefix and
  // reports a clean EOF; the state converges to the same prefix.
  KvStore second;
  RecoveryReport r2 = recover_log(media, second);
  AW_CHECK(r2.io_status.ok());
  AW_CHECK(!r2.corruption_detected);
  AW_CHECK(r2.clean_eof);
  AW_CHECK(!r2.truncated);
  AW_CHECK(second.snapshot() == state_after_first);
  AW_CHECK_EQ(media.size(), r2.last_good_offset);
}

void test_sink_failure_aborts_without_truncation() {
  MemoryStorage media;
  WalWriter writer(media, 1, false);
  AW_CHECK(writer.append_batch(make_synth_batch(1, 2, 10, 1)).ok());
  AW_CHECK(writer.append_batch(make_synth_batch(2, 2, 10, 2)).ok());
  const std::uint64_t size_before = media.size();

  class FailingSink final : public BatchSink {
  public:
    bool apply_batch(std::uint64_t, const WriteBatch&) override { return false; }
  } failing;

  RecoveryReport report = recover_log(media, failing);
  AW_CHECK(report.sink_failed);
  AW_CHECK(report.io_status.ok());  // IO itself is fine; scan completed
  AW_CHECK(!report.truncated);
  AW_CHECK_EQ(media.size(), size_before);  // log untouched
}

void test_crafted_count_mismatch_is_strictly_rejected() {
  // Build a valid payload for one entry, then forge a header claiming two
  // entries while recomputing BOTH checksums correctly. The structural decoder
  // must still reject the record.
  WriteBatch one_entry;
  one_entry.put("k", "v");
  std::vector<std::uint8_t> payload;
  AW_CHECK(one_entry.encode_payload(payload));

  BatchHeader header;
  header.batch_id = 99;
  header.payload_len = payload.size();
  header.entry_count = 2;  // lie
  header.flags = 0;
  header.payload_crc = crc32c(payload);
  std::uint8_t raw[kHeaderSize] = {};
  encode_header_raw(raw, header);
  header.header_crc = crc32c(raw, 32);
  put_u32le(raw + 32, header.header_crc);

  MemoryStorage media;
  media.append(raw, kHeaderSize);
  media.append(payload.data(), payload.size());

  RecordingSink sink;
  RecoveryReport report = recover_log(media, sink);
  AW_CHECK(report.corruption_detected);
  AW_CHECK_EQ(static_cast<int>(report.corruption),
              static_cast<int>(WalError::EntryCountMismatch));
  AW_CHECK_EQ(sink.batches.size(), 0u);
  AW_CHECK_EQ(media.size(), 0u);  // truncated back to offset 0
}

void test_file_corruption_truncates_to_boundary() {
  const std::string dir = atomwal::test::test_work_dir();
  const std::string path = dir + "/recovery-corrupt.log";
  ::unlink(path.c_str());

  std::vector<WriteBatch> batches = atomwal::test::make_block_spanning_fixture();
  {
    PosixFileStorage file;
    AW_CHECK(PosixFileStorage::open(path, file, true).ok());
    WalWriter writer(file, 1, true);
    for (const WriteBatch& batch : batches) {
      AW_CHECK(writer.append_batch(batch).ok());
    }
  }

  std::vector<std::uint64_t> starts, ends;
  atomwal::test::record_offsets(batches, starts, ends);

  // Flip a byte inside record index 2 via a raw pwrite on a fresh fd.
  const std::uint64_t flip_offset = starts[2] + kHeaderSize + 10;
  int fd = ::open(path.c_str(), O_RDWR);
  AW_CHECK(fd >= 0);
  std::uint8_t original = 0;
  AW_CHECK(::pread(fd, &original, 1, static_cast<off_t>(flip_offset)) == 1);
  std::uint8_t flipped = static_cast<std::uint8_t>(original ^ 0xFFu);
  AW_CHECK(::pwrite(fd, &flipped, 1, static_cast<off_t>(flip_offset)) == 1);
  ::fsync(fd);
  ::close(fd);

  KvStore store;
  RecoveryReport report = recover_file(path, store);
  AW_CHECK(report.io_status.ok());
  AW_CHECK(report.corruption_detected);
  AW_CHECK_EQ(report.bad_record_offset, starts[2]);
  AW_CHECK_EQ(report.last_good_offset, starts[2]);
  AW_CHECK(report.truncated);
  AW_CHECK_EQ(report.batches_replayed, 2ull);
  AW_CHECK(store.snapshot() == atomwal::test::oracle_prefix(batches, 2));

  struct stat st {};
  AW_CHECK(::stat(path.c_str(), &st) == 0);
  AW_CHECK_EQ(static_cast<std::uint64_t>(st.st_size), starts[2]);

  ::unlink(path.c_str());
}

}  // namespace

int main() {
  test_memory_happy_path_and_oracle();
  test_file_reopen_replays_and_continues();
  test_recovery_is_idempotent_after_truncation();
  test_sink_failure_aborts_without_truncation();
  test_crafted_count_mismatch_is_strictly_rejected();
  test_file_corruption_truncates_to_boundary();
  return atomwal::test::finish_suite("test_recovery");
}
