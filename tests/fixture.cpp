#include "fixture.hpp"

#include "ubifs/ubifs.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace fixture {
namespace {

void put16(std::uint8_t *p, std::uint16_t value) {
    p[0] = static_cast<std::uint8_t>(value >> 8U);
    p[1] = static_cast<std::uint8_t>(value);
}

void put32(std::uint8_t *p, std::uint32_t value) {
    p[0] = static_cast<std::uint8_t>(value >> 24U);
    p[1] = static_cast<std::uint8_t>(value >> 16U);
    p[2] = static_cast<std::uint8_t>(value >> 8U);
    p[3] = static_cast<std::uint8_t>(value);
}

void put64(std::uint8_t *p, std::uint64_t value) {
    put32(p, static_cast<std::uint32_t>(value >> 32U));
    put32(p + 4, static_cast<std::uint32_t>(value));
}

void put_key(std::uint8_t *p, std::uint32_t ino, std::uint32_t type_word) {
    put32(p, ino);
    put32(p + 4, type_word);
    std::memset(p + 8, 0, 8);
}

void begin_node(std::uint8_t *p, std::uint32_t type, std::uint32_t length, std::uint64_t sqnum,
                std::uint8_t group = 0) {
    std::memset(p, 0, length);
    put32(p, ubifs::kNodeMagic);
    put64(p + 8, sqnum);
    p[16] = static_cast<std::uint8_t>(type);
    p[17] = group;
    put16(p + 18, 0);
    put32(p + 20, length);
}

void seal_node(std::uint8_t *p, std::uint32_t length) {
    put32(p + 4, ubifs::crc32_ubi(0xFFFFFFFFU, p + 8, length - 8U));
}

void write_index_branch(std::uint8_t *p, std::uint32_t lnum, std::uint32_t offset,
                        std::uint32_t length, std::uint32_t ino, std::uint32_t second) {
    put32(p, lnum);
    put32(p + 4, offset);
    put32(p + 8, length);
    put_key(p + 12, ino, second);
}

std::vector<std::uint8_t> make_ubifs_payload() {
    std::vector<std::uint8_t> image(
        static_cast<std::size_t>(kLebSize) * kLebCount, 0xFFU);

    auto *sb = image.data();
    begin_node(sb, 6, 4096, 1, 6);
    put16(sb + 24, 0);
    sb[26] = 0;
    sb[27] = 0;
    put32(sb + 28, 0);
    put32(sb + 32, 8);
    put32(sb + 36, kLebSize);
    put32(sb + 40, kLebCount);
    put32(sb + 44, kLebCount);
    put64(sb + 48, 16ULL * 1024ULL * 1024ULL);
    put32(sb + 56, 3);
    put32(sb + 60, 3);
    put32(sb + 64, 1);
    put32(sb + 68, 1);
    put32(sb + 72, 8);
    put32(sb + 76, 1);
    put32(sb + 80, 4);
    put16(sb + 84, 0);
    put32(sb + 88, 0);
    put32(sb + 92, 0);
    put64(sb + 96, 0);
    put32(sb + 104, 1);
    for (std::uint32_t i = 0; i < 16; ++i) {
        sb[108 + i] = static_cast<std::uint8_t>(0xA0U + i);
    }
    put32(sb + 124, 1);
    seal_node(sb, 4096);

    for (std::uint32_t copy = 0; copy < 2; ++copy) {
        auto *mst = image.data() + static_cast<std::size_t>(1 + copy) * kLebSize;
        begin_node(mst, 7, 512, 2 + copy, 6);
        put64(mst + 24, 4);
        put64(mst + 32, 7 + copy);
        put32(mst + 40, 0);
        put32(mst + 44, 6);
        put32(mst + 48, 0);
        put32(mst + 52, kRootLnum);
        put32(mst + 56, 0);
        put32(mst + 60, 7);
        put32(mst + 64, 0);
        put32(mst + 68, 6);
        put32(mst + 72, 512);
        put32(mst + 76, 6);
        put32(mst + 80, 0);
        put32(mst + 84, 0);
        put32(mst + 88, 1);
        put32(mst + 92, 0);
        put64(mst + 96, 0);
        put64(mst + 104, 0);
        put64(mst + 112, 0);
        put64(mst + 120, 0);
        seal_node(mst, 512);
    }

    auto *lprops = image.data() + static_cast<std::size_t>(6) * kLebSize;
    std::memset(lprops, 0, 512);
    put32(lprops, ubifs::kNodeMagic);
    put16(lprops + 8, 0);
    lprops[10] = 1;
    lprops[11] = 0;
    put32(lprops + 4, lpt_crc(std::span<const std::uint8_t>(lprops, 512)));

    auto *ltab = image.data() + static_cast<std::size_t>(7) * kLebSize;
    std::memset(ltab, 0, 512);
    put32(ltab, ubifs::kNodeMagic);
    put16(ltab + 8, 0xFFFF);
    ltab[10] = 0;
    ltab[11] = 0;
    put32(ltab + 4, lpt_crc(std::span<const std::uint8_t>(ltab, 512)));

    auto *root = image.data() + static_cast<std::size_t>(kRootLnum) * kLebSize;
    begin_node(root, 9, 32 + 3 * 28, 100, 2);
    put16(root + 24, 3);
    put16(root + 26, 0);
    write_index_branch(root + 32, kInoLnum, 0, 160, 1, 0x00000000U);
    write_index_branch(root + 60, kDataLnum, 0, 68, 1, 0x01000000U);
    write_index_branch(root + 88, kDentLnum, 0, 70, 1, 0x02000001U);
    seal_node(root, 32 + 3 * 28);

    auto *ino = image.data() + static_cast<std::size_t>(kInoLnum) * kLebSize;
    begin_node(ino, 0, 160, 101, 3);
    put_key(ino + 24, 1, 0);
    put64(ino + 40, 101);
    put64(ino + 48, 64);
    put64(ino + 56, 1);
    put64(ino + 64, 1);
    put64(ino + 72, 1);
    put32(ino + 80, 1);
    put32(ino + 84, 0);
    put32(ino + 88, 0);
    put32(ino + 92, 0100644U);
    put32(ino + 96, 0);
    put64(ino + 100, 0);
    put32(ino + 108, 0);
    put32(ino + 112, 0);
    put32(ino + 116, 0);
    put64(ino + 120, 0);
    put16(ino + 128, 0);
    seal_node(ino, 160);

    auto *data = image.data() + static_cast<std::size_t>(kDataLnum) * kLebSize;
    begin_node(data, 1, 68, 102, 4);
    put_key(data + 24, 1, 0x01000000U);
    put32(data + 40, 16);
    put16(data + 44, 0);
    put16(data + 46, 0);
    for (std::uint32_t i = 0; i < 16; ++i) {
        data[52 + i] = static_cast<std::uint8_t>(i);
    }
    put32(data + 48, ubifs::crc32_ubi(0xFFFFFFFFU, data + 52, 16));
    seal_node(data, 68);

    auto *dent = image.data() + static_cast<std::size_t>(kDentLnum) * kLebSize;
    begin_node(dent, 2, 70, 103, 3);
    put_key(dent + 24, 1, 0x02000001U);
    put64(dent + 40, 2);
    put64(dent + 48, 103);
    dent[56] = 1;
    put16(dent + 64, 4);
    std::memcpy(dent + 66, "file", 4);
    seal_node(dent, 70);

    return image;
}

void write_ec(std::uint8_t *p, std::uint64_t erase_counter, std::uint32_t image_seq) {
    std::memset(p, 0, 64);
    put32(p, ubifs::kUbiEcMagic);
    p[4] = 1;
    put64(p + 8, erase_counter);
    put32(p + 16, kVidOffset);
    put32(p + 20, kDataOffset);
    put32(p + 24, image_seq);
    put32(p + 60, ubifs::crc32_ubi(0xFFFFFFFFU, p, 60));
}

void write_vid(std::uint8_t *p, std::uint32_t volume_id, std::uint32_t lnum) {
    std::memset(p, 0, 64);
    put32(p, ubifs::kUbiVidMagic);
    p[4] = 1;
    p[5] = 3;
    p[6] = 0;
    p[7] = 0;
    put32(p + 8, volume_id);
    put32(p + 12, lnum);
    put32(p + 16, kLebSize);
    put32(p + 20, kLebCount);
    put32(p + 24, 0);
    put64(p + 28, 1000 + lnum);
    put32(p + 48, ubifs::crc32_ubi(0xFFFFFFFFU, p, 48));
}

} // namespace

std::uint32_t node_crc(std::span<const std::uint8_t> node) {
    return ubifs::crc32_ubi(0xFFFFFFFFU, node.data() + 8, node.size() - 8);
}

std::uint32_t lpt_crc(std::span<const std::uint8_t> node) {
    return ubifs::crc32_ubi(0xFFFFFFFFU, node.data() + 8, node.size() - 8);
}

Image make_raw_ubifs() {
    return Image{make_ubifs_payload(), false};
}

Image make_ubi_image(std::uint32_t volume_id) {
    const auto payload = make_ubifs_payload();
    Image result;
    result.wrapped = true;
    result.bytes.assign(static_cast<std::size_t>(kPebSize) * kLebCount, 0xFFU);
    for (std::uint32_t lnum = 0; lnum < kLebCount; ++lnum) {
        auto *peb = result.bytes.data() + static_cast<std::size_t>(lnum) * kPebSize;
        write_ec(peb, 1000 + lnum, 7);
        write_vid(peb + kVidOffset, volume_id, lnum);
        std::memcpy(peb + kDataOffset,
                    payload.data() + static_cast<std::size_t>(lnum) * kLebSize, kLebSize);
    }
    return result;
}

void reseal_ubifs_node(std::vector<std::uint8_t> &image, std::uint32_t lnum,
                       std::uint32_t offset) {
    const std::uint32_t base = image.size() == static_cast<std::size_t>(kLebSize) * kLebCount
                                   ? lnum * kLebSize
                                   : lnum * kPebSize + kDataOffset;
    auto *node = image.data() + base + offset;
    const std::uint32_t length = (static_cast<std::uint32_t>(node[20]) << 24U) |
                                 (static_cast<std::uint32_t>(node[21]) << 16U) |
                                 (static_cast<std::uint32_t>(node[22]) << 8U) |
                                 static_cast<std::uint32_t>(node[23]);
    seal_node(node, length);
}

} // namespace fixture
