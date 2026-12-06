#include "dht/hash.hpp"

#include <string>

#include "test_util.hpp"

using namespace dht;

DHT_TEST(hash_is_deterministic) {
  DHT_REQUIRE_EQ(hash_name("file-0001.dat"), hash_name("file-0001.dat"));
  DHT_REQUIRE(hash_name("a") == hash_name(std::string("a")));
}

DHT_TEST(hash_distinguishes_names) {
  DHT_REQUIRE(hash_name("alpha") != hash_name("alphb"));
  DHT_REQUIRE(hash_name("") != hash_name("x"));
  DHT_REQUIRE(hash_name("rename-a") != hash_name("rename-b"));
}

DHT_TEST(hash_coverage_is_wide) {
  // Different name families must spread across all high bits of the ring.
  std::uint32_t or_mask = 0U;
  std::uint32_t and_mask = 0xFFFFFFFFU;
  for (int index = 0; index < 2000; ++index) {
    const std::uint32_t value =
        hash_name("spread-" + std::to_string(index));
    or_mask |= value;
    and_mask &= value;
  }
  DHT_REQUIRE_EQ(or_mask, 0xFFFFFFFFU);
  DHT_REQUIRE(and_mask == 0U);
}

DHT_TEST(hash_hex_format) {
  DHT_REQUIRE_EQ(to_hex(0U), std::string("00000000"));
  DHT_REQUIRE_EQ(to_hex(0xDEADBEEFU), std::string("deadbeef"));
  DHT_REQUIRE_EQ(to_hex(0xFFFFFFFFU), std::string("ffffffff"));
}

DHT_TEST_MAIN()
