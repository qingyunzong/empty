#include "mini_blobdb/blobdb.hpp"

#include <utility>

namespace mini_blobdb {

Snapshot::Snapshot(std::uint64_t seq, BlobDB* blob_db)
    : seq_(seq), blob_db_(blob_db) {
  if (blob_db_ != nullptr) {
    blob_db_->RegisterSnapshot(seq_);
  }
}

Snapshot::Snapshot(Snapshot&& other) noexcept
    : seq_(other.seq_), blob_db_(other.blob_db_) {
  other.blob_db_ = nullptr;
  other.seq_ = 0;
}

Snapshot& Snapshot::operator=(Snapshot&& other) noexcept {
  if (this != &other) {
    Reset();
    seq_ = other.seq_;
    blob_db_ = other.blob_db_;
    other.blob_db_ = nullptr;
    other.seq_ = 0;
  }
  return *this;
}

Snapshot::~Snapshot() {
  Reset();
}

void Snapshot::Reset() {
  if (blob_db_ != nullptr) {
    blob_db_->ReleaseSnapshot(seq_);
    blob_db_ = nullptr;
    seq_ = 0;
  }
}

}  // namespace mini_blobdb
