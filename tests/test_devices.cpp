#include "test_helpers.hpp"

using namespace dmsnap;
using namespace dmsnap_test;

TEST_CASE(memory_device_roundtrip_and_bounds) {
    MemoryByteDevice device(128);
    std::uint8_t payload[16] = {0, 1, 2, 3, 4, 5, 6, 7,
                                8, 9, 10, 11, 12, 13, 14, 15};
    device.writeBytes(48, payload, 16);
    std::uint8_t back[16] = {};
    device.readBytes(48, back, 16);
    CHECK(bytesEqual(payload, back, 16));

    CHECK_THROWS(device.readBytes(120, back, 16));
    CHECK_THROWS(device.writeBytes(120, payload, 16));
    CHECK_EQ(device.size(), static_cast<std::size_t>(128));
}

TEST_CASE(file_device_persistence_reopen_and_truncate) {
    TempDir temp;
    const std::string path = temp.file("device.bin");
    {
        auto device = FileByteDevice::create(path, 1024);
        std::uint8_t block[64];
        fillWrite(block, 64, 7);
        device->writeBytes(128, block, 64);
        device->flush();
        CHECK_EQ(device->size(), static_cast<std::size_t>(1024));
    }

    {
        auto reopened = FileByteDevice::openExisting(path);
        CHECK_EQ(reopened->size(), static_cast<std::size_t>(1024));
        std::uint8_t back[64] = {};
        reopened->readBytes(128, back, 64);
        std::uint8_t expected[64];
        fillWrite(expected, 64, 7);
        CHECK(bytesEqual(back, expected, 64));
    }

    // Simulate truncation after a crash: cut the file at byte 200.
    std::error_code ec;
    std::filesystem::resize_file(path, 200, ec);
    CHECK(!ec);
    {
        auto truncated = FileByteDevice::openExisting(path);
        CHECK_EQ(truncated->size(), static_cast<std::size_t>(200));
        // Read spanning the EOF returns zero-filled tail instead of throwing.
        std::uint8_t back[64] = {0xAA};
        truncated->readBytes(160, back, 64);  // bytes 160..223, EOF at 200
        bool tail_zero = true;
        for (std::size_t i = 40; i < 64; ++i) {  // 200 - 160 = 40 valid bytes
            if (back[i] != 0) tail_zero = false;
        }
        CHECK(tail_zero);
    }
}
