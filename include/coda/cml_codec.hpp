#pragma once

#include "coda/cml_record.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace coda::codec {

inline constexpr std::string_view kMagic = "CODA-CML-1\n";
inline constexpr std::uint32_t kFormatVersion = 1U;
inline constexpr std::uint64_t kMaxPayloadBytes = 512ULL * 1024ULL * 1024ULL;

class CmlFormatError : public std::runtime_error {
public:
    explicit CmlFormatError(const std::string& message) : std::runtime_error(message) {}
};

inline std::uint32_t crc32(const std::uint8_t* data, std::size_t length) {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= static_cast<std::uint32_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            if ((crc & 1U) != 0U) {
                crc = (crc >> 1) ^ 0xEDB88320U;
            } else {
                crc >>= 1;
            }
        }
    }
    return ~crc;
}

class ByteWriter {
public:
    void writeU8(std::uint8_t value) {
        buffer_.push_back(value);
    }

    void writeU16(std::uint16_t value) {
        for (int shift = 0; shift < 16; shift += 8) {
            buffer_.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
        }
    }

    void writeU32(std::uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) {
            buffer_.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
        }
    }

    void writeU64(std::uint64_t value) {
        for (int shift = 0; shift < 64; shift += 8) {
            buffer_.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFULL));
        }
    }

    void writeBytes(const std::uint8_t* data, std::size_t length) {
        if (length != 0) {
            buffer_.insert(buffer_.end(), data, data + length);
        }
    }

    void writeBlob(const std::vector<std::uint8_t>& value) {
        if (value.size() > kMaxPayloadBytes) {
            throw CmlFormatError("blob exceeds supported CML payload limit");
        }
        writeU64(static_cast<std::uint64_t>(value.size()));
        writeBytes(value.data(), value.size());
    }

    void writeString(const std::string& value) {
        if (value.size() > kMaxPayloadBytes) {
            throw CmlFormatError("string exceeds supported CML payload limit");
        }
        writeU64(static_cast<std::uint64_t>(value.size()));
        writeBytes(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
    }

    void writeVersionVector(const VersionVector& vv) {
        writeU32(static_cast<std::uint32_t>(vv.size()));
        for (const auto& entry : vv.entries()) {
            writeString(entry.first);
            writeU64(entry.second);
        }
    }

    const std::vector<std::uint8_t>& buffer() const {
        return buffer_;
    }

    std::vector<std::uint8_t> take() {
        return std::move(buffer_);
    }

private:
    std::vector<std::uint8_t> buffer_;
};

class ByteReader {
public:
    ByteReader(const std::uint8_t* data, std::size_t length) : data_(data), length_(length) {}

    std::uint8_t readU8() {
        require(1);
        return data_[position_++];
    }

    std::uint16_t readU16() {
        require(2);
        std::uint16_t value = 0;
        for (int shift = 0; shift < 16; shift += 8) {
            value |= static_cast<std::uint16_t>(static_cast<std::uint16_t>(data_[position_++]) << shift);
        }
        return value;
    }

    std::uint32_t readU32() {
        require(4);
        std::uint32_t value = 0;
        for (int shift = 0; shift < 32; shift += 8) {
            value |= static_cast<std::uint32_t>(data_[position_++]) << shift;
        }
        return value;
    }

    std::uint64_t readU64() {
        require(8);
        std::uint64_t value = 0;
        for (int shift = 0; shift < 64; shift += 8) {
            value |= static_cast<std::uint64_t>(data_[position_++]) << shift;
        }
        return value;
    }

    std::vector<std::uint8_t> readBlob() {
        const std::uint64_t length = readU64();
        if (length > kMaxPayloadBytes || length > static_cast<std::uint64_t>(remaining())) {
            throw CmlFormatError("invalid CML blob length");
        }
        std::vector<std::uint8_t> result(length);
        if (length != 0) {
            std::memcpy(result.data(), data_ + position_, static_cast<std::size_t>(length));
            position_ += static_cast<std::size_t>(length);
        }
        return result;
    }

    std::string readString() {
        const std::uint64_t length = readU64();
        if (length > kMaxPayloadBytes || length > static_cast<std::uint64_t>(remaining())) {
            throw CmlFormatError("invalid CML string length");
        }
        std::string result;
        if (length != 0) {
            result.resize(static_cast<std::size_t>(length));
            std::memcpy(result.data(), data_ + position_, static_cast<std::size_t>(length));
            position_ += static_cast<std::size_t>(length);
        }
        return result;
    }

    VersionVector readVersionVector() {
        const std::uint32_t count = readU32();
        if (count > 1024U) {
            throw CmlFormatError("too many VersionVector entries");
        }
        VersionVector result;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::string replica = readString();
            const std::uint64_t clock = readU64();
            result.set(replica, clock);
        }
        return result;
    }

    std::size_t remaining() const {
        return length_ - position_;
    }

private:
    void require(std::size_t bytes) {
        if (bytes > remaining()) {
            throw CmlFormatError("truncated CML record");
        }
    }

    const std::uint8_t* data_;
    std::size_t length_;
    std::size_t position_ = 0;
};

inline std::vector<std::uint8_t> encodeRecord(const CmlRecord& record) {
    ByteWriter writer;
    writer.writeU32(kFormatVersion);
    writer.writeU64(record.sequence);
    writer.writeU8(static_cast<std::uint8_t>(record.op));
    writer.writeU64(record.object_fid);
    writer.writeU64(record.parent_fid);
    writer.writeU64(record.target_object_fid);
    writer.writeU64(record.target_parent_fid);
    writer.writeString(record.name);
    writer.writeString(record.target_name);
    writer.writeU32(record.mode);
    writer.writeU64(record.size);
    writer.writeBlob(record.data);
    writer.writeVersionVector(record.precondition_vv);
    writer.writeVersionVector(record.target_precondition_vv);
    writer.writeVersionVector(record.mutation_vv);
    writer.writeString(record.client_id);
    writer.writeU64(record.lamport_timestamp);
    return writer.take();
}

inline CmlRecord decodeRecord(const std::vector<std::uint8_t>& payload) {
    ByteReader reader(payload.data(), payload.size());
    const std::uint32_t version = reader.readU32();
    if (version != kFormatVersion) {
        throw CmlFormatError("unsupported CML record format version");
    }
    CmlRecord record;
    record.sequence = reader.readU64();
    const std::uint8_t opValue = reader.readU8();
    if (opValue < static_cast<std::uint8_t>(OpType::Create) ||
        opValue > static_cast<std::uint8_t>(OpType::Truncate)) {
        throw CmlFormatError("unknown CML operation");
    }
    record.op = static_cast<OpType>(opValue);
    record.object_fid = reader.readU64();
    record.parent_fid = reader.readU64();
    record.target_object_fid = reader.readU64();
    record.target_parent_fid = reader.readU64();
    record.name = reader.readString();
    record.target_name = reader.readString();
    record.mode = reader.readU32();
    record.size = reader.readU64();
    record.data = reader.readBlob();
    record.precondition_vv = reader.readVersionVector();
    record.target_precondition_vv = reader.readVersionVector();
    record.mutation_vv = reader.readVersionVector();
    record.client_id = reader.readString();
    record.lamport_timestamp = reader.readU64();
    if (reader.remaining() != 0) {
        throw CmlFormatError("trailing bytes in CML record");
    }
    return record;
}

inline std::vector<std::uint8_t> encodeFrame(const CmlRecord& record) {
    std::vector<std::uint8_t> payload = encodeRecord(record);
    if (payload.size() > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
        throw CmlFormatError("CML record is too large for a frame");
    }
    ByteWriter frame;
    frame.writeU32(static_cast<std::uint32_t>(payload.size()));
    frame.writeBytes(payload.data(), payload.size());
    frame.writeU32(crc32(payload.data(), payload.size()));
    return frame.take();
}

enum class FrameReadStatus {
    Ok,
    EndOfFile,
    Incomplete,
    Corrupt,
};

struct FrameReadResult {
    FrameReadStatus status = FrameReadStatus::EndOfFile;
    std::vector<std::uint8_t> payload;
};

inline FrameReadResult readFrame(std::istream& input) {
    std::uint8_t lengthBytes[4] = {};
    input.read(reinterpret_cast<char*>(lengthBytes), sizeof(lengthBytes));
    std::streamsize lengthRead = input.gcount();
    if (lengthRead == 0 && input.eof()) {
        return {FrameReadStatus::EndOfFile, {}};
    }
    if (lengthRead != static_cast<std::streamsize>(sizeof(lengthBytes))) {
        return {FrameReadStatus::Incomplete, {}};
    }
    ByteReader lengthReader(lengthBytes, sizeof(lengthBytes));
    const std::uint32_t payloadLength = lengthReader.readU32();
    if (payloadLength > kMaxPayloadBytes) {
        return {FrameReadStatus::Corrupt, {}};
    }

    std::vector<std::uint8_t> payload(static_cast<std::size_t>(payloadLength));
    if (payloadLength != 0) {
        input.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
        if (input.gcount() != static_cast<std::streamsize>(payload.size())) {
            return {FrameReadStatus::Incomplete, {}};
        }
    }

    std::uint8_t crcBytes[4] = {};
    input.read(reinterpret_cast<char*>(crcBytes), sizeof(crcBytes));
    if (input.gcount() != static_cast<std::streamsize>(sizeof(crcBytes))) {
        return {FrameReadStatus::Incomplete, {}};
    }
    ByteReader crcReader(crcBytes, sizeof(crcBytes));
    const std::uint32_t expectedCrc = crcReader.readU32();
    const std::uint32_t actualCrc = crc32(payload.data(), payload.size());
    if (expectedCrc != actualCrc) {
        return {FrameReadStatus::Corrupt, {}};
    }
    return {FrameReadStatus::Ok, std::move(payload)};
}

} // namespace coda::codec
