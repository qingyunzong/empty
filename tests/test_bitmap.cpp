#include <iostream>

#include "lve/bitmap_store.hpp"
#include "test_check.hpp"

using namespace lve;

int main() {
  try {
    ActiveBitmap bitmap(128);
    bitmap.set(1, true);
    bitmap.set(64, true);
    bitmap.set(65, true);
    bitmap.set(128, true);
    LVE_REQUIRE(bitmap.active_count() == 4);
    LVE_REQUIRE(bitmap.is_active(1));
    LVE_REQUIRE(bitmap.is_active(64));
    LVE_REQUIRE(bitmap.is_active(65));
    LVE_REQUIRE(bitmap.is_active(128));
    LVE_REQUIRE(!bitmap.is_active(2));

    bitmap.set(65, false);
    LVE_REQUIRE(bitmap.active_count() == 3);
    LVE_REQUIRE(!bitmap.is_active(65));

    const std::vector<std::byte> encoded = bitmap.encode();
    const std::optional<ActiveBitmap> decoded = ActiveBitmap::decode(encoded);
    LVE_REQUIRE(decoded.has_value());
    LVE_REQUIRE(*decoded == bitmap);

    std::vector<std::byte> corrupted = encoded;
    corrupted.back() = static_cast<std::byte>(
        std::to_integer<unsigned char>(corrupted.back()) ^ 0xFFU);
    LVE_REQUIRE(!ActiveBitmap::decode(corrupted).has_value());
    LVE_REQUIRE(!ActiveBitmap::decode(std::span<const std::byte>(encoded).subspan(0, 10)).has_value());

    const std::filesystem::path directory = lve_test::unique_directory("bitmap-store");
    BitmapStore store(directory);
    store.save(bitmap);
    const std::optional<ActiveBitmap> loaded = store.load();
    LVE_REQUIRE(loaded.has_value());
    LVE_REQUIRE(*loaded == bitmap);

    std::cout << "lve_test_bitmap: OK\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "lve_test_bitmap failed: " << error.what() << '\n';
    return 1;
  }
}
