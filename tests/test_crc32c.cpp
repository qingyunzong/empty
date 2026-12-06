#include <cstdint>
#include <cstring>
#include <string>

#include "titan/crc32c.h"
#include "test_framework.h"

using titan::Crc32C;

TEST(Crc32cKnownAnswer) {
  const std::string sample = "123456789";
  ASSERT_EQ(Crc32C::Compute(sample.data(), sample.size()), 0xE3069283U);
  ASSERT_EQ(Crc32C::Compute("", 0), 0x00000000U);

  const uint8_t bytes[] = {0x00, 0x01, 0x02, 0xFF, 0x80, 0x7F};
  const uint32_t one_shot = Crc32C::Compute(bytes, sizeof(bytes));
  Crc32C::Hasher hasher;
  hasher.Update(bytes, 2);
  hasher.Update(bytes + 2, 1);
  hasher.Update(bytes + 3, 3);
  ASSERT_EQ(hasher.Final(), one_shot);
}

TEST(Crc32cMixedChunks) {
  std::string payload;
  payload.resize(4096);
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<char>((i * 31U + 7U) & 0xFFU);
  }
  const uint32_t expected = Crc32C::Compute(payload.data(), payload.size());
  Crc32C::Hasher hasher;
  for (std::size_t offset = 0; offset < payload.size();) {
    std::size_t chunk = 1 + (offset % 64);
    if (offset + chunk > payload.size()) {
      chunk = payload.size() - offset;
    }
    hasher.Update(payload.data() + offset, chunk);
    offset += chunk;
  }
  ASSERT_EQ(hasher.Final(), expected);
}
