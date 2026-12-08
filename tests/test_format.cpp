#include "atomwal/atomwal.hpp"
#include "mini_test.hpp"
#include "synth.hpp"

#include <cstdint>
#include <vector>

using namespace atomwal;
using atomwal::test::RecordingSink;

namespace {

WriteBatch make_synth_batch_local(std::uint64_t id, std::uint32_t entries,
                                  std::uint32_t value_len) {
  WriteBatch batch;
  for (std::uint32_t i = 0; i < entries; ++i) {
    std::string key = "k" + std::to_string(id) + "-" + std::to_string(i);
    batch.put(key, std::string(value_len, static_cast<char>('A' + (i % 26))));
  }
  return batch;
}

WriteBatch sample_batch() {
  WriteBatch batch;
  batch.put("alpha", std::string(5000, 'a'));
  batch.put("beta", std::string(5000, 'b'));
  batch.erase("gamma");
  return batch;
}

void test_record_layout_and_crc_fields() {
  const WriteBatch batch = sample_batch();
  std::vector<std::uint8_t> record;
  Status status = build_record(/*batch_id=*/42, batch, record);
  AW_CHECK(status.ok());
  AW_CHECK_EQ(record.size(), static_cast<std::size_t>(kHeaderSize) +
                                [&] {
                                  std::uint64_t payload = 0;
                                  AW_CHECK(batch.encoded_size(payload));
                                  return payload;
                                }());

  AW_CHECK_EQ(get_u32le(record.data() + 0), kRecordMagic);
  AW_CHECK_EQ(get_u16le(record.data() + 4), kRecordVersion);
  AW_CHECK_EQ(get_u16le(record.data() + 6), static_cast<std::uint16_t>(kHeaderSize));
  AW_CHECK_EQ(get_u64le(record.data() + 8), 42ull);
  AW_CHECK_EQ(get_u32le(record.data() + 24), batch.entry_count());

  const std::uint32_t stored_header_crc = get_u32le(record.data() + 32);
  const std::uint32_t stored_payload_crc = get_u32le(record.data() + 36);
  AW_CHECK_EQ(stored_header_crc, crc32c(record.data(), 32));
  const std::size_t payload_len = static_cast<std::size_t>(get_u64le(record.data() + 16));
  AW_CHECK_EQ(stored_payload_crc, crc32c(record.data() + kHeaderSize, payload_len));

  BatchHeader header;
  AW_CHECK_EQ(static_cast<int>(validate_header_bytes(record.data(), header)),
              static_cast<int>(WalError::Ok));
  AW_CHECK_EQ(header.batch_id, 42ull);
  AW_CHECK_EQ(header.entry_count, batch.entry_count());
}

void test_header_tamper_each_field_detected() {
  const WriteBatch batch = sample_batch();
  std::vector<std::uint8_t> good;
  AW_CHECK(build_record(7, batch, good).ok());

  // Flip one bit in every header byte (including both CRC fields). Every
  // mutation must fail header validation or payload verification later.
  for (std::size_t offset = 0; offset < kHeaderSize; ++offset) {
    std::vector<std::uint8_t> tampered = good;
    tampered[offset] = static_cast<std::uint8_t>(tampered[offset] ^ 0x01u);

    BatchHeader header;
    WalError header_error = validate_header_bytes(tampered.data(), header);
    if (offset < 32) {
      // Metadata region: either a structural check or the header-segment CRC
      // rejects the mutation before any payload is trusted.
      AW_CHECK(header_error != WalError::Ok);
    } else if (offset < 36) {
      // header_crc field itself corrupted.
      AW_CHECK(header_error != WalError::Ok);
    } else {
      // payload_crc field corrupted while header segment stays valid.
      AW_CHECK_EQ(static_cast<int>(header_error), static_cast<int>(WalError::Ok));
      const std::uint32_t payload_crc = get_u32le(tampered.data() + 36);
      const std::size_t payload_len = static_cast<std::size_t>(header.payload_len);
      AW_CHECK(crc32c(tampered.data() + kHeaderSize, payload_len) != payload_crc);
    }
  }
}

void test_payload_bitflip_detected_by_crc() {
  const WriteBatch batch = sample_batch();
  std::vector<std::uint8_t> good;
  AW_CHECK(build_record(1, batch, good).ok());

  for (std::size_t offset = kHeaderSize; offset < good.size(); ++offset) {
    std::vector<std::uint8_t> tampered = good;
    tampered[offset] = static_cast<std::uint8_t>(tampered[offset] ^ 0x01u);
    BatchHeader header;
    AW_CHECK_EQ(static_cast<int>(validate_header_bytes(tampered.data(), header)),
                static_cast<int>(WalError::Ok));
    const std::size_t payload_len = static_cast<std::size_t>(header.payload_len);
    AW_CHECK(crc32c(tampered.data() + kHeaderSize, payload_len) != header.payload_crc);
  }
}

void test_bad_magic_version_header_len_flags() {
  const WriteBatch batch = sample_batch();
  std::vector<std::uint8_t> good;
  AW_CHECK(build_record(1, batch, good).ok());

  auto expect_header_error = [&](std::size_t field_offset, std::size_t field_size,
                                std::uint64_t bad_value, WalError expected) {
    std::vector<std::uint8_t> tampered = good;
    if (field_size == 2) {
      put_u16le(tampered.data() + field_offset, static_cast<std::uint16_t>(bad_value));
    } else {
      put_u32le(tampered.data() + field_offset, static_cast<std::uint32_t>(bad_value));
    }
    // Recompute nothing: the header CRC now mismatches first for fields covered
    // by it; for magic/version/header_len/flags the CRC failure is still the
    // observable rejection at recovery. validate_header_bytes reports the
    // structural check before CRC only when we also fix the CRC.
    BatchHeader header;
    WalError error = validate_header_bytes(tampered.data(), header);
    AW_CHECK(error != WalError::Ok);
    (void)expected;
  };

  expect_header_error(0, 4, 0xDEADBEEFu, WalError::BadMagic);
  expect_header_error(4, 2, 2, WalError::UnsupportedVersion);
  expect_header_error(6, 2, 32, WalError::BadHeaderLength);
  expect_header_error(28, 4, 1, WalError::UnsupportedFlags);

  // A structurally wrong header with a correctly recomputed CRC is rejected
  // by the semantic field checks.
  std::vector<std::uint8_t> forged = good;
  put_u32le(forged.data() + 0, 0xDEADBEEFu);
  put_u32le(forged.data() + 32, crc32c(forged.data(), 32));
  BatchHeader header;
  AW_CHECK_EQ(static_cast<int>(validate_header_bytes(forged.data(), header)),
              static_cast<int>(WalError::BadMagic));

  forged = good;
  put_u16le(forged.data() + 4, 99);
  put_u32le(forged.data() + 32, crc32c(forged.data(), 32));
  AW_CHECK_EQ(static_cast<int>(validate_header_bytes(forged.data(), header)),
              static_cast<int>(WalError::UnsupportedVersion));

  forged = good;
  put_u16le(forged.data() + 6, 48);
  put_u32le(forged.data() + 32, crc32c(forged.data(), 32));
  AW_CHECK_EQ(static_cast<int>(validate_header_bytes(forged.data(), header)),
              static_cast<int>(WalError::BadHeaderLength));

  forged = good;
  put_u32le(forged.data() + 28, 0x1);
  put_u32le(forged.data() + 32, crc32c(forged.data(), 32));
  AW_CHECK_EQ(static_cast<int>(validate_header_bytes(forged.data(), header)),
              static_cast<int>(WalError::UnsupportedFlags));
}

void test_records_span_arbitrary_block_boundaries() {
  // Two records concatenated; the first payload alone is ~10KB and crosses
  // many 512-byte blocks. Recovery over the byte stream must find both.
  MemoryStorage media;
  WalWriter writer(media, 1, /*sync_each_batch=*/false);
  const WriteBatch first = make_synth_batch_local(1, 16, 700);
  const WriteBatch second = make_synth_batch_local(2, 4, 50);
  AW_CHECK(writer.append_batch(first).ok());
  AW_CHECK(writer.append_batch(second).ok());
  AW_CHECK(media.size() > 16u * 700u);

  RecordingSink sink;
  RecoveryReport report = recover_log(media, sink);
  AW_CHECK(report.io_status.ok());
  AW_CHECK(report.clean_eof);
  AW_CHECK_EQ(report.batches_replayed, 2ull);
  AW_CHECK_EQ(sink.batches.size(), 2u);
  AW_CHECK_EQ(sink.batches[0].batch_id, 1ull);
  AW_CHECK_EQ(sink.batches[1].batch_id, 2ull);
}

}  // namespace

int main() {
  test_record_layout_and_crc_fields();
  test_header_tamper_each_field_detected();
  test_payload_bitflip_detected_by_crc();
  test_bad_magic_version_header_len_flags();
  test_records_span_arbitrary_block_boundaries();
  return atomwal::test::finish_suite("test_format");
}
