// Genuine process-crash injection: a forked child writes three fully synced
// small batches followed by one ~29 KB multi-block batch using 512-byte
// chunked pwrite calls. After exactly 5000 bytes of the big record (a torn
// prefix spanning physical blocks) the child SIGKILLs itself, modelling power
// loss / hard crash mid-write. The parent then runs the real recovery kernel
// on the surviving file and asserts strict prefix rollback.

#include "atomwal/atomwal.hpp"
#include "mini_test.hpp"
#include "synth.hpp"

#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <string>

using namespace atomwal;
using atomwal::test::make_synth_batch;
using atomwal::test::RecordingSink;
using atomwal::test::TeeSink;

namespace {

// Splits every append into block-sized chunks and kills the process once the
// current append has persisted `crash_prefix` bytes (with a final short
// chunk when the crash point is not chunk aligned).
class ChunkedCrashStorage final : public ILogStorage {
public:
  ChunkedCrashStorage(ILogStorage& inner, std::size_t chunk_size,
                      std::size_t crash_prefix)
      : inner_(inner), chunk_size_(chunk_size), crash_prefix_(crash_prefix) {}

  [[nodiscard]] std::uint64_t size() const override { return inner_.size(); }

  [[nodiscard]] Status read_at(std::uint64_t offset, std::uint8_t* dst,
                               std::size_t n) const override {
    return inner_.read_at(offset, dst, n);
  }

  Status append(const std::uint8_t* data, std::size_t n) override {
    std::size_t done = 0;
    while (done < n) {
      const std::size_t chunk = std::min(chunk_size_, n - done);
      if (!crashed_ && done + chunk > crash_prefix_) {
        const std::size_t keep = crash_prefix_ > done ? crash_prefix_ - done : 0;
        if (keep > 0) {
          Status partial = inner_.append(data + done, keep);
          if (!partial.ok()) {
            return partial;
          }
          done += keep;
        }
        crashed_ = true;
        std::fprintf(stderr,
                     "crash harness: SIGKILL after %zu bytes of in-flight record\n",
                     crash_prefix_);
        std::fflush(stderr);
        ::kill(::getpid(), SIGKILL);
        ::_exit(137);
      }
      Status written = inner_.append(data + done, chunk);
      if (!written.ok()) {
        return written;
      }
      done += chunk;
    }
    return Status::success();
  }

  Status truncate(std::uint64_t new_size) override { return inner_.truncate(new_size); }
  Status sync() override { return inner_.sync(); }

private:
  ILogStorage& inner_;
  std::size_t chunk_size_;
  std::size_t crash_prefix_;
  bool crashed_ = false;
};

[[noreturn]] void run_crash_child(const std::string& path) {
  PosixFileStorage file;
  Status open_status = PosixFileStorage::open(path, file, /*create=*/true);
  if (!open_status.ok()) {
    std::fprintf(stderr, "child open failed: %s\n", open_status.message.c_str());
    ::_exit(2);
  }

  ChunkedCrashStorage crash(file, /*chunk_size=*/512, /*crash_prefix=*/5000);
  WalWriter writer(crash, 1, /*sync_each_batch=*/true);

  for (std::uint64_t id = 1; id <= 3; ++id) {
    Status status = writer.append_batch(make_synth_batch(id, 3, 200, 0x99));
    if (!status.ok()) {
      std::fprintf(stderr, "child batch %llu failed: %s\n",
                   static_cast<unsigned long long>(id),
                   wal_error_message(status.code).data());
      ::_exit(3);
    }
  }

  // ~29 KB batch spanning many 512-byte blocks; the crash storage kills the
  // child mid-append after 5000 persisted bytes.
  WriteBatch big_batch = make_synth_batch(4, 24, 1200, 0x99);
  Status status = writer.append_batch(big_batch);
  std::fprintf(stderr, "child: big batch unexpectedly returned: %s\n",
               wal_error_message(status.code).data());
  ::_exit(4);
}

std::vector<WriteBatch> durable_prefix() {
  return {make_synth_batch(1, 3, 200, 0x99), make_synth_batch(2, 3, 200, 0x99),
          make_synth_batch(3, 3, 200, 0x99)};
}

}  // namespace

int main() {
  const std::string dir = atomwal::test::test_work_dir();
  const std::string path = dir + "/real-crash-wal.log";
  ::unlink(path.c_str());

  const pid_t child = ::fork();
  if (child == 0) {
    run_crash_child(path);
  }

  int wait_status = 0;
  const pid_t waited = ::waitpid(child, &wait_status, 0);
  AW_CHECK_EQ(static_cast<int>(waited), static_cast<int>(child));
  AW_CHECK(WIFSIGNALED(wait_status));
  AW_CHECK_EQ(WTERMSIG(wait_status), SIGKILL);

  struct stat file_stat {};
  AW_CHECK(::stat(path.c_str(), &file_stat) == 0);
  std::printf("post-crash WAL size: %lld bytes (torn big batch included)\n",
              static_cast<long long>(file_stat.st_size));
  AW_CHECK(file_stat.st_size > 5000);

  PosixFileStorage file;
  AW_CHECK(PosixFileStorage::open(path, file, /*create=*/false).ok());

  RecordingSink recorder;
  KvStore store;
  TeeSink tee{&recorder, &store};
  RecoveryReport report = recover_log(file, tee);
  AW_CHECK(report.io_status.ok());
  AW_CHECK(report.corruption_detected);
  AW_CHECK_EQ(static_cast<int>(report.corruption),
              static_cast<int>(WalError::TruncatedRecord));
  AW_CHECK_EQ(recorder.batches.size(), 3u);
  AW_CHECK_EQ(report.batches_replayed, 3ull);
  AW_CHECK(report.truncated);
  AW_CHECK_EQ(report.truncated_bytes, 5000ull);
  AW_CHECK_EQ(file.size(), report.last_good_offset);

  const std::vector<WriteBatch> prefix = durable_prefix();
  AW_CHECK(store.snapshot() == atomwal::test::oracle_prefix(prefix, 3));

  struct stat after_stat {};
  AW_CHECK(::stat(path.c_str(), &after_stat) == 0);
  AW_CHECK_EQ(static_cast<std::uint64_t>(after_stat.st_size), report.last_good_offset);
  std::printf("strict truncation removed %llu torn/corrupt bytes; boundary=%llu\n",
              static_cast<unsigned long long>(report.truncated_bytes),
              static_cast<unsigned long long>(report.last_good_offset));

  // Restart once more on the truncated file: the three durable batches replay
  // cleanly and the result is identical (idempotent recovery).
  RecordingSink recorder2;
  KvStore store2;
  TeeSink tee2{&recorder2, &store2};
  RecoveryReport second = recover_file(path, tee2);
  AW_CHECK(second.io_status.ok());
  AW_CHECK(second.clean_eof);
  AW_CHECK(!second.corruption_detected);
  AW_CHECK_EQ(recorder2.batches.size(), 3u);
  AW_CHECK(store2.snapshot() == store.snapshot());

  ::unlink(path.c_str());
  if (atomwal::test::failure_count() == 0) {
    std::printf("REAL_CRASH_RESULT: fork+SIGKILL mid multi-block write recovered "
                "to the last intact boundary with ZERO_HALF_BATCH_LEAK\n");
  }
  return atomwal::test::finish_suite("test_real_crash");
}
