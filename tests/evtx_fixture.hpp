#ifndef EVTX_GUARD_TEST_FIXTURE_HPP
#define EVTX_GUARD_TEST_FIXTURE_HPP

#include "evtx_guard/evtx_guard.hpp"

#include <cstring>
#include <stdexcept>
#include <vector>

namespace evtx_guard_test {

using evtx_guard::Crc32;
using evtx_guard::kChunkDataOffset;
using evtx_guard::kChunkHeaderCrcFirstSize;
using evtx_guard::kChunkHeaderCrcSecondOffset;
using evtx_guard::kChunkHeaderCrcSecondSize;
using evtx_guard::kChunkHeaderSize;
using evtx_guard::kChunkSize;
using evtx_guard::kChunkChecksumOffset;
using evtx_guard::kChunkDataChecksumOffset;
using evtx_guard::kChunkFlagsOffset;
using evtx_guard::kChunkTemplateTableOffset;
using evtx_guard::kFileHeaderSize;
using evtx_guard::kFileChecksumOffset;
using evtx_guard::kFileMagic;
using evtx_guard::kChunkMagic;
using evtx_guard::kRecordMagic;

using Bytes = std::vector<std::byte>;

inline unsigned char* raw_bytes(Bytes& value) {
    return reinterpret_cast<unsigned char*>(value.data());
}

inline const unsigned char* raw_bytes(const Bytes& value) {
    return reinterpret_cast<const unsigned char*>(value.data());
}

inline void put_u8(Bytes& value, std::size_t offset, std::uint8_t number) {
    raw_bytes(value)[offset] = number;
}

inline void put_u16(Bytes& value, std::size_t offset, std::uint16_t number) {
    raw_bytes(value)[offset] = static_cast<unsigned char>(number & 0xFFU);
    raw_bytes(value)[offset + 1] =
        static_cast<unsigned char>((number >> 8) & 0xFFU);
}

inline void put_u32(Bytes& value, std::size_t offset, std::uint32_t number) {
    for (int i = 0; i < 4; ++i) {
        raw_bytes(value)[offset + static_cast<std::size_t>(i)] =
            static_cast<unsigned char>((number >> (8 * i)) & 0xFFU);
    }
}

inline void put_u64(Bytes& value, std::size_t offset, std::uint64_t number) {
    for (int i = 0; i < 8; ++i) {
        raw_bytes(value)[offset + static_cast<std::size_t>(i)] =
            static_cast<unsigned char>((number >> (8 * i)) & 0xFFU);
    }
}

inline void append_u8(Bytes& value, std::uint8_t number) {
    value.push_back(static_cast<std::byte>(number));
}

inline void append_u32(Bytes& value, std::uint32_t number) {
    for (int i = 0; i < 4; ++i) {
        append_u8(value, static_cast<std::uint8_t>((number >> (8 * i)) & 0xFFU));
    }
}

inline void append_bytes(Bytes& value,
                         std::initializer_list<std::uint8_t> bytes) {
    for (std::uint8_t byte : bytes) {
        append_u8(value, byte);
    }
}

class ChunkBuilder {
public:
    ChunkBuilder() : chunk_(kChunkSize, std::byte{0}) {
        std::memcpy(raw_bytes(chunk_), kChunkMagic.data(), kChunkMagic.size());
        put_u32(chunk_, 40, 0x80U);
    }

    Bytes& bytes() { return chunk_; }
    const Bytes& bytes() const { return chunk_; }
    std::span<const std::byte> span() const { return chunk_; }
    std::uint32_t cursor() const { return cursor_; }
    std::uint32_t record_count() const {
        return static_cast<std::uint32_t>(records_.size());
    }
    std::uint32_t last_record_start() const {
        return records_.empty() ? 0U : records_.back().start;
    }

    std::uint32_t add_record(const Bytes& payload, std::uint64_t identifier = 0) {
        const std::uint32_t start = cursor_;
        const std::uint32_t size =
            24U + static_cast<std::uint32_t>(payload.size()) + 4U;
        if (static_cast<std::uint64_t>(start) + size > kChunkSize) {
            throw std::runtime_error("record does not fit in chunk");
        }

        std::memcpy(raw_bytes(chunk_) + start, kRecordMagic.data(),
                    kRecordMagic.size());
        put_u32(chunk_, start + 4, size);
        put_u64(chunk_, start + 8,
                identifier == 0 ? next_identifier_++ : identifier);
        put_u64(chunk_, start + 16, 0x01D9CB2F662D3780ULL);
        if (!payload.empty()) {
            std::memcpy(raw_bytes(chunk_) + start + 24, payload.data(),
                        payload.size());
        }
        put_u32(chunk_, start + size - 4, size);

        records_.push_back(Record{start, size, identifier == 0
                                                      ? next_identifier_ - 1
                                                      : identifier});
        cursor_ = start + size;
        used_end_ = std::max(used_end_, cursor_);
        return start;
    }

    Bytes instance_payload(std::uint32_t template_offset,
                           std::uint32_t template_id = 1001U) {
        Bytes payload;
        append_bytes(payload, {0x0FU, 0x03U, 0x01U, 0x00U});
        append_template_marker(payload, template_offset, template_id);
        append_u32(payload, 0);
        append_u8(payload, 0x00U);
        return payload;
    }

    Bytes template_marker(std::uint32_t template_offset,
                          std::uint32_t template_id = 1001U) {
        Bytes marker;
        append_template_marker(marker, template_offset, template_id);
        return marker;
    }

    Bytes template_skeleton(const std::vector<std::uint32_t>& children,
                            std::uint32_t template_id = 1001U) {
        Bytes skeleton;
        append_bytes(skeleton, {0x0FU, 0x03U, 0x01U, 0x00U});
        append_u8(skeleton, 0x01U);
        append_u8(skeleton, 0x02U);
        for (std::size_t i = 0; i < children.size(); ++i) {
            append_template_marker(skeleton, children[i],
                                    template_id + static_cast<std::uint32_t>(i) + 1U);
        }
        append_u8(skeleton, 0x04U);
        append_u8(skeleton, 0x00U);
        return skeleton;
    }

    std::uint32_t add_template(std::uint32_t target, std::uint32_t template_id,
                               const Bytes& skeleton) {
        const std::uint32_t data_offset = target + 9U;
        if (static_cast<std::uint64_t>(data_offset) + 24U + skeleton.size() >
            kChunkSize) {
            throw std::runtime_error("template does not fit in chunk");
        }

        put_u8(chunk_, target, 0);
        put_u32(chunk_, target + 1, template_id);
        put_u32(chunk_, target + 5, data_offset);
        put_u32(chunk_, data_offset + 16,
                static_cast<std::uint32_t>(skeleton.size()));
        put_u32(chunk_, data_offset + 20, 0);
        std::memcpy(raw_bytes(chunk_) + data_offset + 24, skeleton.data(),
                    skeleton.size());
        used_end_ = std::max(
            used_end_,
            data_offset + 24U + static_cast<std::uint32_t>(skeleton.size()));
        return data_offset + 24U;
    }

    void set_template_table_entry(std::uint32_t index,
                                  std::uint32_t offset) {
        put_u32(chunk_, kChunkTemplateTableOffset + 4U * index, offset);
    }

    void set_used_end(std::uint32_t end) { used_end_ = end; }

    void finalize(std::uint32_t free_offset = 0) {
        const std::uint32_t free_end =
            free_offset == 0 ? used_end_ : free_offset;
        if (free_end < kChunkDataOffset || free_end > kChunkSize) {
            throw std::runtime_error("invalid chunk free-space offset");
        }

        put_u64(chunk_, 8, 1);
        put_u64(chunk_, 16, static_cast<std::uint64_t>(records_.size()));
        put_u64(chunk_, 24, records_.empty() ? 0U : records_.front().id);
        put_u64(chunk_, 32, records_.empty() ? 0U : records_.back().id);
        put_u32(chunk_, 40, 0x80U);
        put_u32(chunk_, kChunkLastRecordOffsetField,
                records_.empty() ? 0U : records_.back().start);
        put_u32(chunk_, kChunkFreeSpaceOffsetField, free_end);
        recompute_checksums(free_end);
    }

    void recompute_checksums(std::uint32_t free_end) {
        const std::uint32_t data_crc = Crc32::compute(
            std::span<const std::byte>(chunk_.data() + kChunkDataOffset,
                                       free_end - kChunkDataOffset));
        put_u32(chunk_, kChunkDataChecksumOffset, data_crc);
        put_u32(chunk_, kChunkFlagsOffset, 0);

        Crc32 header_crc;
        header_crc.update(chunk_.data(), kChunkHeaderCrcFirstSize);
        header_crc.update(chunk_.data() + kChunkHeaderCrcSecondOffset,
                          kChunkHeaderCrcSecondSize);
        put_u32(chunk_, kChunkChecksumOffset, header_crc.finish());
    }

private:
    struct Record {
        std::uint32_t start;
        std::uint32_t size;
        std::uint64_t id;
    };

    static constexpr std::size_t kChunkLastRecordOffsetField = 44;
    static constexpr std::size_t kChunkFreeSpaceOffsetField = 48;

    static void append_template_marker(Bytes& output,
                                       std::uint32_t target,
                                       std::uint32_t template_id) {
        append_u8(output, 0x0CU);
        append_u8(output, 0x00U);
        append_u32(output, template_id);
        append_u32(output, target);
    }

    Bytes chunk_;
    std::vector<Record> records_;
    std::uint32_t cursor_ = kChunkDataOffset;
    std::uint32_t used_end_ = kChunkDataOffset;
    std::uint64_t next_identifier_ = 1001;
};

class EvtxFileBuilder {
public:
    explicit EvtxFileBuilder(std::uint32_t chunk_count = 1)
        : file_(kFileHeaderSize +
                    static_cast<std::size_t>(chunk_count) * kChunkSize,
                std::byte{0}),
          chunk_count_(static_cast<std::uint16_t>(chunk_count)) {
        write_file_header();
    }

    Bytes& bytes() { return file_; }
    const Bytes& bytes() const { return file_; }
    std::span<const std::byte> span() const { return file_; }

    void write_chunk(std::uint32_t index, const ChunkBuilder& chunk) {
        const std::size_t offset =
            kFileHeaderSize + static_cast<std::size_t>(index) * kChunkSize;
        std::memcpy(file_.data() + offset, chunk.bytes().data(), kChunkSize);
    }

    void write_chunk_bytes(std::uint32_t index, const Bytes& chunk) {
        const std::size_t offset =
            kFileHeaderSize + static_cast<std::size_t>(index) * kChunkSize;
        std::memcpy(file_.data() + offset, chunk.data(), kChunkSize);
    }

    void write_file_header() {
        std::memcpy(raw_bytes(file_), kFileMagic.data(), kFileMagic.size());
        put_u64(file_, 8, 0);
        put_u64(file_, 16,
                chunk_count_ == 0 ? 0U
                                  : static_cast<std::uint64_t>(chunk_count_ - 1));
        put_u64(file_, 24, 1);
        put_u32(file_, 32, 0x80U);
        put_u16(file_, 36, 1);
        put_u16(file_, 38, 3);
        put_u16(file_, 40, static_cast<std::uint16_t>(kFileHeaderSize));
        put_u16(file_, 42, chunk_count_);
        put_u32(file_, 120, 0);
        put_u32(file_, kFileChecksumOffset,
                Crc32::compute(std::span<const std::byte>(file_.data(), 120)));
    }

    static std::uint64_t chunk_file_offset(std::uint32_t index) {
        return kFileHeaderSize +
               static_cast<std::uint64_t>(index) * kChunkSize;
    }

private:
    Bytes file_;
    std::uint16_t chunk_count_;
};

inline EvtxFileBuilder make_valid_file(std::uint32_t chunk_count,
                                       std::uint32_t records_per_chunk) {
    EvtxFileBuilder file(chunk_count);
    constexpr std::uint32_t template_offset = 0x1000U;
    for (std::uint32_t chunk_index = 0; chunk_index < chunk_count;
         ++chunk_index) {
        ChunkBuilder chunk;
        chunk.add_template(template_offset, 1001U, chunk.template_skeleton({}));
        chunk.set_template_table_entry(0, template_offset);
        for (std::uint32_t record_index = 0;
             record_index < records_per_chunk; ++record_index) {
            const std::uint64_t identifier =
                1001ULL + static_cast<std::uint64_t>(chunk_index) *
                              records_per_chunk +
                record_index;
            chunk.add_record(
                chunk.instance_payload(template_offset, 1001U), identifier);
        }
        chunk.finalize();
        file.write_chunk(chunk_index, chunk);
    }
    file.write_file_header();
    return file;
}

inline EvtxFileBuilder make_valid_fixture(std::uint32_t record_count = 3) {
    return make_valid_file(1, record_count);
}

inline EvtxFileBuilder make_valid_multi_chunk_fixture(
        std::uint32_t chunk_count = 2, std::uint32_t records_per_chunk = 3) {
    return make_valid_file(chunk_count, records_per_chunk);
}

} // namespace evtx_guard_test

#endif
