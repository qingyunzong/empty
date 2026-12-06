#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "titan/blob_file.h"
#include "titan/status.h"

namespace titan {

struct BlobManagerOptions {
  std::string directory;
  // Rotate to a new BlobFile once the active file would exceed this size.
  uint64_t max_file_size = 64ULL * 1024 * 1024;
  std::size_t block_payload_target = 4096;
  bool sync_on_finish = true;
};

// Owns the BlobFile directory: allocates file numbers, runs the single active
// append writer (foreground separation and GC rewrites share it), tracks
// finished files, caches thread-safe readers and performs physical deletion.
class BlobManager {
 public:
  using FileLifecycleCallback =
      std::function<void(uint64_t file_number, uint64_t file_size)>;

  explicit BlobManager(BlobManagerOptions options);

  Status Open();
  // Invoked when a new file number is allocated (size 0) and again when the
  // file is sealed (final size).
  void SetFileCreatedCallback(FileLifecycleCallback callback);
  void SetFileFinishedCallback(FileLifecycleCallback callback);

  // Append a separated record (used both by foreground large-value writes and
  // by GC live-record rewrites). Returns the new BlobIndex.
  Status WriteRecord(std::string_view key, std::string_view value,
                     BlobIndex* index);

  // Finish and register the active file (called at engine shutdown / quiesce).
  Status FlushActive();

  // Open a fresh reader for a finished file (GC scan use).
  Status OpenReader(uint64_t file_number,
                     std::unique_ptr<BlobFileReader>* reader) const;

  // Return a shared, thread-safe cached reader for point lookups. The returned
  // shared_ptr keeps the underlying fd alive even if the file is unlinked.
  std::shared_ptr<BlobFileReader> GetCachedReader(uint64_t file_number);

  std::vector<uint64_t> FileNumbers() const;
  bool HasFile(uint64_t file_number) const;
  uint64_t FileSize(uint64_t file_number) const;

  // Unlink a finished file and drop its registry/cache entries. Reports the
  // file size through deleted_size when non-null.
  Status DeleteFile(uint64_t file_number, uint64_t* deleted_size = nullptr);

  uint64_t created_bytes_total() const;
  uint64_t reclaimed_bytes_total() const;
  std::size_t file_count() const;

 private:
  struct FileInfo {
    std::string path;
    uint64_t size = 0;
  };

  std::string PathFor(uint64_t file_number) const;
  Status EnsureActiveWriterLocked();
  Status FinishActiveWriterLocked();
  Status RotateLocked();

  mutable std::mutex mutex_;
  BlobManagerOptions options_;
  FileLifecycleCallback on_file_created_;
  FileLifecycleCallback on_file_finished_;

  uint64_t next_file_number_ = 1;
  uint64_t active_file_number_ = 0;
  std::unique_ptr<BlobFileWriter> active_writer_;
  std::unordered_map<uint64_t, FileInfo> files_;
  std::unordered_map<uint64_t, std::shared_ptr<BlobFileReader>>
      reader_cache_;

  uint64_t created_bytes_total_ = 0;
  uint64_t reclaimed_bytes_total_ = 0;
};

}  // namespace titan
