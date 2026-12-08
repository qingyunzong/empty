#include "sb/wal_codec.hpp"

#include "sb_test_util.hpp"

#include <array>
#include <stdexcept>
#include <string>
#include <vector>

using namespace sb;

void test_crc32_known_vector() {
    const std::array<std::uint8_t, 9> check = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    SB_CHECK_EQ(crc32_ieee(std::span<const std::uint8_t>(check)), 0xCBF43926U);
}

void test_frame_roundtrip() {
    WalRecord record;
    record.sequence = 123456789ULL;
    record.operation = WalOp::Put;
    record.key = "table/key-é";
    record.value = std::string("value\0with\0nul", 15);

    const std::vector<std::uint8_t> frame = encode_wal_frame(record);
    SB_CHECK_EQ(frame.size(), kWalHeaderSize + record.key.size() + record.value.size());

    WalRecord decoded;
    std::size_t consumed = 0;
    const FrameDecodeResult result =
        decode_wal_frame(std::span<const std::uint8_t>(frame), decoded, consumed);
    SB_CHECK_EQ(result.error, FrameDecodeError::Ok);
    SB_CHECK_EQ(consumed, frame.size());
    SB_CHECK_EQ(decoded.sequence, record.sequence);
    SB_CHECK_EQ(static_cast<int>(decoded.operation), static_cast<int>(record.operation));
    SB_CHECK(decoded.key == record.key);
    SB_CHECK(decoded.value == record.value);

    const WalRecord delete_record = make_delete_record(7, "deleted-key");
    const std::vector<std::uint8_t> delete_frame = encode_wal_frame(delete_record);
    WalRecord decoded_delete;
    std::size_t delete_consumed = 0;
    SB_CHECK_EQ(decode_wal_frame(delete_frame, decoded_delete, delete_consumed).error,
               FrameDecodeError::Ok);
    SB_CHECK_EQ(decoded_delete.operation, WalOp::Delete);
    SB_CHECK_EQ(decoded_delete.key, "deleted-key");
    SB_CHECK(decoded_delete.value.empty());
}

void test_truncated_and_corrupt_frames() {
    const WalRecord record = make_put_record(9, "key", "value-payload");
    const std::vector<std::uint8_t> frame = encode_wal_frame(record);

    WalRecord decoded;
    std::size_t consumed = 0;
    SB_CHECK_EQ(decode_wal_frame(std::span<const std::uint8_t>().first(0),
                                 decoded, consumed)
                     .error,
                 FrameDecodeError::NeedMoreHeader);

    SB_CHECK_EQ(decode_wal_frame(std::span<const std::uint8_t>(frame).first(16),
                                 decoded, consumed)
                     .error,
                 FrameDecodeError::NeedMoreHeader);

    SB_CHECK_EQ(decode_wal_frame(std::span<const std::uint8_t>(frame).first(frame.size() - 1),
                                 decoded, consumed)
                     .error,
                 FrameDecodeError::NeedMorePayload);

    std::vector<std::uint8_t> bad_magic = frame;
    bad_magic[0] = static_cast<std::uint8_t>('X');
    SB_CHECK_EQ(decode_wal_frame(bad_magic, decoded, consumed).error,
               FrameDecodeError::BadMagic);

    std::vector<std::uint8_t> bad_version = frame;
    write_le16(bad_version.data() + 4, 99);
    SB_CHECK_EQ(decode_wal_frame(bad_version, decoded, consumed).error,
               FrameDecodeError::UnsupportedVersion);

    std::vector<std::uint8_t> bad_crc = frame;
    bad_crc[kWalHeaderSize] ^= 0xFFU;
    SB_CHECK_EQ(decode_wal_frame(bad_crc, decoded, consumed).error,
               FrameDecodeError::BadChecksum);
}

void test_payload_limit() {
    const WalRecord record = make_put_record(1, "key", "too-large");
    bool threw = false;
    try {
        static_cast<void>(encode_wal_frame(record, 4));
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    SB_CHECK(threw);

    const std::vector<std::uint8_t> frame = encode_wal_frame(record);
    WalRecord decoded;
    std::size_t consumed = 0;
    SB_CHECK_EQ(decode_wal_frame(frame, decoded, consumed, 4).error,
               FrameDecodeError::PayloadTooLarge);
}

int main() {
    test_crc32_known_vector();
    test_frame_roundtrip();
    test_truncated_and_corrupt_frames();
    test_payload_limit();
    return 0;
}
