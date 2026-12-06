#include "titan/blob_manager.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

namespace titan {

BlobManager::BlobManager(BlobManagerOptions options)
    : options_(std::move(options)) {}

Status BlobManager::Open() {
  if (options_.directory.empty()) {
    return Status::InvalidArgument("BlobManager: empty directory");
  }
  if (::mkdir(options_.directory.c_str(), 0755) != 0 && errno != EEXIST) {
    return Status::IoError(std::string("Cannot create blob directory ") +
                           options_.directory + ": " + std::strerror(errno));
  }
  struct stat directory_stat {};
  if (::stat(options_.directory.c_str(), &directory_stat) != 0 ||
      !S_ISDIR(directory_stat.st_mode)) {
    return Status::IoError(std::string("Blob directory is not a directory: ") +
                           options_.directory);
  }
  return Status::OK();
}

void BlobManager::SetFileCreatedCallback(FileLifecycleCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_file_created_ = std::move(callback);
}

void BlobManager::SetFileFinishedCallback(FileLifecycleCallback callback) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_file_finished_ = std::move(callback);
}

std::string BlobManager::PathFor(uint64_t file_number) const {
  return options_.directory + "/blob-" + std::to_string(file_number) +
         ".titan";
}

Status BlobManager::EnsureActiveWriterLocked() {
  if (active_writer_ != nullptr) {
    return Status::OK();
  }
  const uint64_t file_number = next_file_number_++;
  const std::string path = PathFor(file_number);
  BlobFileOptions writer_options;
  writer_options.block_payload_target = options_.block_payload_target;
  writer_options.sync_on_finish = options_.sync_on_finish;
  std::unique_ptr<BlobFileWriter> writer;
  Status status = BlobFileWriter::Create(path, file_number, writer_options,
                                         &writer);
  if (!status.ok()) {
    return status;
  }
  active_writer_ = std::move(writer);
  active_file_number_ = file_number;
  files_.emplace(file_number, FileInfo{path, 0});
  if (on_file_created_) {
    on_file_created_(file_number, 0);
  }
  return Status::OK();
}

Status BlobManager::FinishActiveWriterLocked() {
  if (active_writer_ == nullptr) {
    return Status::OK();
  }
  const uint64_t file_number = active_file_number_;
  Status status = active_writer_->Finish();
  if (!status.ok()) {
    return status;
  }
  const uint64_t file_size = active_writer_->bytes_written();
  active_writer_.reset();
  active_file_number_ = 0;

  auto it = files_.find(file_number);
  if (it != files_.end()) {
    it->second.size = file_size;
  } else {
    files_.emplace(file_number, FileInfo{PathFor(file_number), file_size});
  }
  created_bytes_total_ += file_size;
  if (on_file_finished_) {
    on_file_finished_(file_number, file_size);
  }
  return Status::OK();
}

Status BlobManager::RotateLocked() {
  Status status = FinishActiveWriterLocked();
  if (!status.ok()) {
    return status;
  }
  return EnsureActiveWriterLocked();
}

Status BlobManager::WriteRecord(std::string_view key,
                                std::string_view value, BlobIndex* index) {
  std::lock_guard<std::mutex> lock(mutex_);
  Status status = EnsureActiveWriterLocked();
  if (!status.ok()) {
    return status;
  }
  const uint64_t estimated_record_size =
      8ULL + static_cast<uint64_t>(key.size()) +
      static_cast<uint64_t>(value.size()) + 4ULL;
  if (active_writer_->bytes_written() > kFileHeaderSize &&
      active_writer_->bytes_written() + estimated_record_size >
          options_.max_file_size) {
    status = RotateLocked();
    if (!status.ok()) {
      return status;
    }
  }
  return active_writer_->Add(key, value, index);
}

Status BlobManager::FlushActive() {
  std::lock_guard<std::mutex> lock(mutex_);
  return FinishActiveWriterLocked();
}

Status BlobManager::OpenReader(
    uint64_t file_number, std::unique_ptr<BlobFileReader>* reader) const {
  std::string path;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = files_.find(file_number);
    if (it == files_.end()) {
      return Status::NotFound("BlobFile number " +
                              std::to_string(file_number) + " is unknown");
    }
    path = it->second.path;
  }
  return BlobFileReader::Open(path, reader);
}

std::shared_ptr<BlobFileReader> BlobManager::GetCachedReader(
    uint64_t file_number) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto cache_it = reader_cache_.find(file_number);
  if (cache_it != reader_cache_.end()) {
    return cache_it->second;
  }
  auto file_it = files_.find(file_number);
  if (file_it == files_.end()) {
    return nullptr;
  }
  std::unique_ptr<BlobFileReader> reader;
  Status status = BlobFileReader::Open(file_it->second.path, &reader);
  if (!status.ok()) {
    // The file may still be the active append file (no footer yet); point
    // reads only need the header and the record at its BlobIndex offset.
    status = BlobFileReader::OpenRandomAccess(file_it->second.path, &reader);
  }
  if (!status.ok()) {
    return nullptr;
  }
  std::shared_ptr<BlobFileReader> shared_reader(std::move(reader));
  reader_cache_.emplace(file_number, shared_reader);
  return shared_reader;
}

std::vector<uint64_t> BlobManager::FileNumbers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<uint64_t> numbers;
  numbers.reserve(files_.size());
  for (const auto& entry : files_) {
    numbers.push_back(entry.first);
  }
  return numbers;
}

bool BlobManager::HasFile(uint64_t file_number) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return files_.find(file_number) != files_.end();
}

uint64_t BlobManager::FileSize(uint64_t file_number) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = files_.find(file_number);
  return it == files_.end() ? 0 : it->second.size;
}

Status BlobManager::DeleteFile(uint64_t file_number,
                                uint64_t* deleted_size) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = files_.find(file_number);
  if (it == files_.end()) {
    return Status::NotFound("BlobFile number " +
                            std::to_string(file_number) + " is unknown");
  }
  const std::string path = it->second.path;
  const uint64_t size = it->second.size;
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    return Status::IoError(std::string("Cannot unlink BlobFile ") + path +
                           ": " + std::strerror(errno));
  }
  reader_cache_.erase(file_number);
  files_.erase(it);
  reclaimed_bytes_total_ += size;
  if (deleted_size != nullptr) {
    *deleted_size = size;
  }
  return Status::OK();
}

uint64_t BlobManager::created_bytes_total() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return created_bytes_total_;
}

uint64_t BlobManager::reclaimed_bytes_total() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return reclaimed_bytes_total_;
}

std::size_t BlobManager::file_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return files_.size();
}

}  // namespace titan
