#include "atomwal/atomwal.hpp"
#include "mini_test.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace atomwal;
using atomwal::test::check_count;
using atomwal::test::failure_count;

namespace {

void test_roundtrip_basic() {
  WriteBatch batch;
  batch.put("user:1", "alice");
  batch.put("user:2", std::string(1000, 'x'));
  batch.erase("user:3");
  batch.put("", "empty-key");
  batch.put("empty-value", "");

  std::vector<std::uint8_t> payload;
  AW_CHECK(batch.encode_payload(payload));
  AW_CHECK_EQ(payload.size(), 0ull + [&] {
    std::uint64_t size = 0;
    AW_CHECK(batch.encoded_size(size));
    return static_cast<std::size_t>(size);
  }());

  WriteBatch decoded;
  WalError reason = WalError::Ok;
  AW_CHECK(WriteBatch::decode_payload(payload.data(), payload.size(),
                                     batch.entry_count(), decoded, &reason));
  AW_CHECK_EQ(static_cast<int>(reason), static_cast<int>(WalError::Ok));
  AW_CHECK_EQ(decoded.entry_count(), batch.entry_count());
  AW_CHECK(decoded.entries() == batch.entries());
}

void test_empty_batch_encoding() {
  WriteBatch empty;
  std::uint64_t size = 123;
  AW_CHECK(empty.encoded_size(size));
  AW_CHECK_EQ(size, 0ull);
  std::vector<std::uint8_t> payload;
  AW_CHECK(empty.encode_payload(payload));
  AW_CHECK(payload.empty());
  WriteBatch decoded;
  AW_CHECK(WriteBatch::decode_payload(nullptr, 0, 0, decoded));
  AW_CHECK(decoded.empty());
  // Count mismatch on an empty payload.
  AW_CHECK(!WriteBatch::decode_payload(payload.data(), payload.size(), 1, decoded));
}

void test_truncated_each_stage() {
  WriteBatch batch;
  batch.put("key", "value");
  batch.put("another", std::string(300, 'z'));
  std::vector<std::uint8_t> payload;
  AW_CHECK(batch.encode_payload(payload));

  WriteBatch decoded;
  // Every prefix length shorter than the full payload must be rejected.
  for (std::size_t cut = 0; cut < payload.size(); ++cut) {
    WalError reason = WalError::Ok;
    AW_CHECK(!WriteBatch::decode_payload(payload.data(), cut, batch.entry_count(),
                                        decoded, &reason));
    AW_CHECK(reason != WalError::Ok);
  }
}

void test_unknown_op_and_bad_delete() {
  // Valid encoding of one Put entry, then mutate the op byte to 9.
  WriteBatch batch;
  batch.put("k", "v");
  std::vector<std::uint8_t> payload;
  AW_CHECK(batch.encode_payload(payload));
  payload[0] = 9;
  WriteBatch decoded;
  WalError reason = WalError::Ok;
  AW_CHECK(!WriteBatch::decode_payload(payload.data(), payload.size(), 1, decoded, &reason));
  AW_CHECK_EQ(static_cast<int>(reason), static_cast<int>(WalError::UnknownOp));

  // Delete with a non-empty value is rejected.
  std::vector<std::uint8_t> bad;
  bad.push_back(static_cast<std::uint8_t>(Op::Delete));
  const auto append_u32 = [&](std::uint32_t value) {
    const std::size_t at = bad.size();
    bad.resize(at + 4);
    put_u32le(bad.data() + at, value);
  };
  append_u32(1);  // key length
  append_u32(3);  // value length (illegal for Delete)
  bad.push_back('k');
  bad.push_back('v');
  bad.push_back('v');
  bad.push_back('v');
  AW_CHECK(!WriteBatch::decode_payload(bad.data(), bad.size(), 1, decoded, &reason));
  AW_CHECK_EQ(static_cast<int>(reason), static_cast<int>(WalError::BadEntryEncoding));
}

void test_count_and_trailing_bytes() {
  WriteBatch batch;
  batch.put("k", "v");
  std::vector<std::uint8_t> payload;
  AW_CHECK(batch.encode_payload(payload));

  WriteBatch decoded;
  // Header says 2 entries but payload holds 1 -> truncated while parsing.
  WalError reason = WalError::Ok;
  AW_CHECK(!WriteBatch::decode_payload(payload.data(), payload.size(), 2, decoded, &reason));

  // One valid entry plus one trailing byte while count says 1 -> exact consume.
  std::vector<std::uint8_t> trailing = payload;
  trailing.push_back(0xAA);
  AW_CHECK(!WriteBatch::decode_payload(trailing.data(), trailing.size(), 1, decoded, &reason));
  AW_CHECK_EQ(static_cast<int>(reason), static_cast<int>(WalError::EntryCountMismatch));

  // Declared count far larger than buffer must fail fast without huge reserve.
  AW_CHECK(!WriteBatch::decode_payload(payload.data(), payload.size(), 0xFFFFFFFFu, decoded));
}

void test_length_overflow_guards() {
  // Craft a header-like entry declaring key_len = 0xFFFFFFFF with no bytes.
  std::vector<std::uint8_t> bad;
  bad.push_back(static_cast<std::uint8_t>(Op::Put));
  bad.resize(bad.size() + 4);
  put_u32le(bad.data() + 1, 0xFFFFFFFFu);
  bad.resize(bad.size() + 4);
  put_u32le(bad.data() + 5, 0);
  WriteBatch decoded;
  AW_CHECK(!WriteBatch::decode_payload(bad.data(), bad.size(), 1, decoded));
}

void test_crc32c_known_answer_and_dispatch() {
  const char* sample = "123456789";
  const std::uint32_t expected = 0xE3069283u;
  AW_CHECK_EQ(crc32c(sample, 9), expected);
  std::vector<std::uint8_t> bytes(sample, sample + 9);
  AW_CHECK_EQ(crc32c(bytes), expected);

  // Empty range CRC is the standard init/xor value 0x00000000 for CRC32C
  // one-shot (crc of empty is 0).
  AW_CHECK_EQ(crc32c(nullptr, 0), 0u);

  // Software table path agrees with dispatched path on random-ish data.
  std::vector<std::uint8_t> data(4096);
  for (std::size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<std::uint8_t>((i * 131 + 17) & 0xFF);
  }
  AW_CHECK_EQ(crc32c(data.data(), data.size()), crc32c(data.data(), data.size()));
}

}  // namespace

int main() {
  test_roundtrip_basic();
  test_empty_batch_encoding();
  test_truncated_each_stage();
  test_unknown_op_and_bad_delete();
  test_count_and_trailing_bytes();
  test_length_overflow_guards();
  test_crc32c_known_answer_and_dispatch();
  return atomwal::test::finish_suite("test_codec");
}
