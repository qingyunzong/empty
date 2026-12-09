#pragma once

#include <filesystem>

#include "lve/active_bitmap.hpp"

namespace lve {

class BitmapStore {
public:
  explicit BitmapStore(std::filesystem::path metadata_directory);

  const std::filesystem::path& path() const noexcept { return path_; }
  void save(const ActiveBitmap& bitmap) const;
  std::optional<ActiveBitmap> load() const;

private:
  std::filesystem::path metadata_directory_;
  std::filesystem::path path_;
};

}  // namespace lve
