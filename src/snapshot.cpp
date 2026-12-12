#include "snapshot.hpp"
#include "wal.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace gpi::detail {

namespace {

constexpr char kSnapshotMagic[4] = {'G', 'P', 'I', 'S'};
constexpr std::uint32_t kSnapshotVersion = 1;

std::string ioError(const std::string& prefix) {
    return prefix + ": " + std::strerror(errno) + " (errno=" + std::to_string(errno) + ")";
}

void writeRaw(int fd, const void* data, std::size_t size) {
    const auto* pointer = static_cast<const unsigned char*>(data);
    while (size > 0) {
        ssize_t written = ::write(fd, pointer, size);
        if (written < 0) {
            if (errno == EINTR) continue;
            throw StorageError(ioError("snapshot write failed"));
        }
        if (written == 0) throw StorageError("snapshot write made no progress");
        pointer += static_cast<std::size_t>(written);
        size -= static_cast<std::size_t>(written);
    }
}

void writeChecked(int fd, const void* data, std::size_t size, std::uint32_t& crc) {
    writeRaw(fd, data, size);
    crc = crc32Update(crc, data, size);
}

void writeU8(int fd, std::uint8_t value, std::uint32_t& crc) {
    char byte = static_cast<char>(value);
    writeChecked(fd, &byte, 1, crc);
}

void writeU32(int fd, std::uint32_t value, std::uint32_t& crc) {
    char bytes[4];
    for (int i = 0; i < 4; ++i) bytes[i] = static_cast<char>((value >> (8 * i)) & 0xffU);
    writeChecked(fd, bytes, sizeof(bytes), crc);
}

void writeU64(int fd, std::uint64_t value, std::uint32_t& crc) {
    char bytes[8];
    for (int i = 0; i < 8; ++i) bytes[i] = static_cast<char>((value >> (8 * i)) & 0xffULL);
    writeChecked(fd, bytes, sizeof(bytes), crc);
}

void writeString(int fd, std::string_view value, std::uint32_t& crc) {
    if (value.size() > kMaxEncodedString) throw GpiError("snapshot string is too large");
    writeU32(fd, static_cast<std::uint32_t>(value.size()), crc);
    writeChecked(fd, value.data(), value.size(), crc);
}

void writeValue(int fd, const Value& value, std::uint32_t& crc) {
    writeU8(fd, static_cast<std::uint8_t>(value.type()), crc);
    writeString(fd, value.payload(), crc);
}

void readExactOrThrow(int fd, void* data, std::size_t size) {
    auto* pointer = static_cast<unsigned char*>(data);
    while (size > 0) {
        ssize_t read_count = ::read(fd, pointer, size);
        if (read_count < 0) {
            if (errno == EINTR) continue;
            throw StorageError(ioError("snapshot read failed"));
        }
        if (read_count == 0) throw CorruptionError("truncated snapshot");
        pointer += static_cast<std::size_t>(read_count);
        size -= static_cast<std::size_t>(read_count);
    }
}

std::uint8_t readU8(int fd, std::uint32_t& crc) {
    char byte{};
    readExactOrThrow(fd, &byte, 1);
    crc = crc32Update(crc, &byte, 1);
    return static_cast<std::uint8_t>(byte);
}

std::uint32_t readU32(int fd, std::uint32_t& crc) {
    char bytes[4]{};
    readExactOrThrow(fd, bytes, sizeof(bytes));
    crc = crc32Update(crc, bytes, sizeof(bytes));
    return ::gpi::detail::readU32(bytes, 0);
}

std::uint64_t readU64(int fd, std::uint32_t& crc) {
    char bytes[8]{};
    readExactOrThrow(fd, bytes, sizeof(bytes));
    crc = crc32Update(crc, bytes, sizeof(bytes));
    return ::gpi::detail::readU64(bytes, 0);
}

std::string readString(int fd, std::uint32_t& crc) {
    const std::uint32_t length = readU32(fd, crc);
    if (length > kMaxEncodedString) throw CorruptionError("snapshot string length is out of range");
    std::string value(length, '\0');
    readExactOrThrow(fd, value.data(), length);
    crc = crc32Update(crc, value.data(), length);
    return value;
}

Value readValue(int fd, std::uint32_t& crc) {
    const auto type = static_cast<ValueType>(readU8(fd, crc));
    std::string payload = readString(fd, crc);
    switch (type) {
        case ValueType::Null:
            if (!payload.empty()) throw CorruptionError("invalid null snapshot value");
            return Value();
        case ValueType::Bool:
            if (payload.size() != 1) throw CorruptionError("invalid bool snapshot value");
            return Value::decode(type, std::move(payload));
        case ValueType::Int64:
            if (payload.size() != 8) throw CorruptionError("invalid int64 snapshot value");
            return Value::decode(type, std::move(payload));
        case ValueType::Double:
            if (payload.size() != 8) throw CorruptionError("invalid double snapshot value");
            return Value::decode(type, std::move(payload));
        case ValueType::String:
        case ValueType::Bytes:
            return Value::decode(type, std::move(payload));
        default:
            throw CorruptionError("unknown snapshot value type");
    }
}

}  // namespace

void writeSnapshot(const std::string& directory, std::uint64_t sequence,
                   const PrimaryTable& primary, bool fsync) {
    const std::string final_path = directory + "/gpi.snapshot";
    const std::string temporary_path = directory + "/gpi.snapshot.tmp";

    int fd = ::open(temporary_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) throw StorageError(ioError("cannot create snapshot temporary file"));

    try {
        std::uint32_t crc = 0xffffffffU;
        writeChecked(fd, kSnapshotMagic, sizeof(kSnapshotMagic), crc);
        writeU32(fd, kSnapshotVersion, crc);
        writeU64(fd, sequence, crc);
        writeU64(fd, static_cast<std::uint64_t>(primary.size()), crc);

        for (const auto& [vertex, properties] : primary) {
            writeU64(fd, vertex, crc);
            writeU32(fd, static_cast<std::uint32_t>(properties.size()), crc);
            properties.forEach([&](const std::string& key, const Value& value) {
                writeString(fd, key, crc);
                writeValue(fd, value, crc);
            });
        }

        const std::uint32_t expected_crc = crc32Finish(crc);
        char crc_bytes[4];
        for (int i = 0; i < 4; ++i) {
            crc_bytes[i] = static_cast<char>((expected_crc >> (8 * i)) & 0xffU);
        }
        writeRaw(fd, crc_bytes, sizeof(crc_bytes));

        if (fsync && ::fsync(fd) != 0) {
            throw StorageError(ioError("snapshot fsync failed"));
        }
        if (::close(fd) != 0) {
            fd = -1;
            throw StorageError(ioError("snapshot close failed"));
        }
        fd = -1;

        if (::rename(temporary_path.c_str(), final_path.c_str()) != 0) {
            throw StorageError(ioError("cannot publish snapshot"));
        }
        fsyncDirectory(directory);
    } catch (...) {
        if (fd >= 0) ::close(fd);
        ::unlink(temporary_path.c_str());
        throw;
    }
}

std::optional<Snapshot> loadSnapshot(const std::string& directory) {
    const std::string path = directory + "/gpi.snapshot";
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        throw StorageError(ioError("cannot open snapshot"));
    }

    try {
        char magic[4]{};
        readExactOrThrow(fd, magic, sizeof(magic));
        if (std::memcmp(magic, kSnapshotMagic, sizeof(kSnapshotMagic)) != 0) {
            throw CorruptionError("invalid snapshot magic");
        }

        std::uint32_t crc = crc32Update(0xffffffffU, magic, sizeof(magic));
        const std::uint32_t version = readU32(fd, crc);
        if (version != kSnapshotVersion) throw CorruptionError("unsupported snapshot version");
        const std::uint64_t sequence = readU64(fd, crc);
        const std::uint64_t vertex_count = readU64(fd, crc);

        Snapshot snapshot;
        snapshot.sequence = sequence;
        snapshot.primary.reserve(static_cast<std::size_t>(vertex_count));

        for (std::uint64_t vertex_index = 0; vertex_index < vertex_count; ++vertex_index) {
            const VertexId vertex = readU64(fd, crc);
            const std::uint32_t property_count = readU32(fd, crc);
            detail::VertexProperties properties;

            for (std::uint32_t property_index = 0; property_index < property_count;
                 ++property_index) {
                std::string key = readString(fd, crc);
                Value value = readValue(fd, crc);
                properties.put(std::move(key), std::move(value));
            }

            snapshot.primary.emplace(vertex, std::move(properties));
        }

        char stored_crc_bytes[4]{};
        readExactOrThrow(fd, stored_crc_bytes, sizeof(stored_crc_bytes));
        const std::uint32_t stored_crc = ::gpi::detail::readU32(stored_crc_bytes, 0);
        const std::uint32_t actual_crc = crc32Finish(crc);
        if (stored_crc != actual_crc) throw CorruptionError("snapshot CRC mismatch");

        char trailing{};
        ssize_t extra = ::read(fd, &trailing, 1);
        if (extra > 0) throw CorruptionError("trailing bytes after snapshot");
        if (extra < 0 && errno != EINTR) throw StorageError(ioError("snapshot trailing read failed"));

        if (::close(fd) != 0) throw StorageError(ioError("snapshot close failed"));
        return snapshot;
    } catch (...) {
        ::close(fd);
        throw;
    }
}

}  // namespace gpi::detail
