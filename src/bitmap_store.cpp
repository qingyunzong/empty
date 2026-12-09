#include "lve/bitmap_store.hpp"

#include "lve/crash_hooks.hpp"
#include "lve/file_util.hpp"

namespace lve {

BitmapStore::BitmapStore(std::filesystem::path metadata_directory)
    : metadata_directory_(std::move(metadata_directory)),
      path_(metadata_directory_ / "active.bitmap") {}

void BitmapStore::save(const ActiveBitmap& bitmap) const {
  file_util::ensure_directory(metadata_directory_);
  const std::vector<std::byte> encoded = bitmap.encode();
  LVE_CRASH_POINT("bitmap:before_atomic_write");
  file_util::write_atomic(path_, encoded);
  LVE_CRASH_POINT("bitmap:after_atomic_write");
}

std::optional<ActiveBitmap> BitmapStore::load() const {
  std::error_code error;
  if (!std::filesystem::exists(path_, error)) {
    return std::nullopt;
  }
  const std::vector<std::byte> bytes = file_util::read_all(path_);
  return ActiveBitmap::decode(bytes);
}

}  // namespace lve
