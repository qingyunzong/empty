#pragma once

#include <bit>
#include <cstdint>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_map>
#include <vector>

namespace gpi {

inline constexpr uint64_t kDefaultCheckpointBytes = 256ULL * 1024ULL * 1024ULL;

class GpiError : public std::runtime_error {
public:
    explicit GpiError(std::string message) : std::runtime_error(std::move(message)) {}
};

class StorageError final : public GpiError {
public:
    using GpiError::GpiError;
};

class CorruptionError final : public GpiError {
public:
    using GpiError::GpiError;
};

enum class ValueType : std::uint8_t {
    Null = 0,
    Bool = 1,
    Int64 = 2,
    Double = 3,
    String = 4,
    Bytes = 5,
};

// Canonically encoded property value. Numeric values use fixed-width big-endian
// payloads so equality and WAL/snapshot bytes are independent of host endianness.
class Value {
public:
    Value() noexcept = default;
    Value(std::nullptr_t) noexcept : type_(ValueType::Null) {}

    explicit Value(bool value)
        : type_(ValueType::Bool), payload_(1, static_cast<char>(value ? 1 : 0)) {}

    explicit Value(std::int64_t value) : type_(ValueType::Int64) {
        appendBigEndian(static_cast<std::uint64_t>(value));
    }

    explicit Value(int value) : Value(static_cast<std::int64_t>(value)) {}

    explicit Value(double value) : type_(ValueType::Double) {
        std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
        if (std::isnan(value)) {
            bits = 0x7ff8000000000000ULL;
        }
        appendBigEndian(bits);
    }

    explicit Value(std::string value)
        : type_(ValueType::String), payload_(std::move(value)) {}
    explicit Value(std::string_view value) : type_(ValueType::String), payload_(value) {}
    explicit Value(const char* value)
        : type_(ValueType::String), payload_(value ? value : "") {}

    static Value bytes(std::string value) {
        Value result;
        result.type_ = ValueType::Bytes;
        result.payload_ = std::move(value);
        return result;
    }

    static Value decode(ValueType type, std::string payload) {
        Value result;
        result.type_ = type;
        result.payload_ = std::move(payload);
        return result;
    }

    ValueType type() const noexcept { return type_; }
    const std::string& payload() const noexcept { return payload_; }

    bool asBool() const;
    std::int64_t asInt64() const;
    double asDouble() const;
    const std::string& asString() const;
    const std::string& asBytes() const;

    std::string canonical() const;
    bool operator==(const Value& other) const;

private:
    void appendBigEndian(std::uint64_t value) {
        payload_.resize(8);
        for (int i = 7; i >= 0; --i) {
            payload_[static_cast<std::size_t>(i)] =
                static_cast<char>((value >> (8 * (7 - i))) & 0xffU);
        }
    }

    ValueType type_ = ValueType::Null;
    std::string payload_;
};

using VertexId = std::uint64_t;
using PropertyMap = std::unordered_map<std::string, Value>;

struct Config {
    std::string directory = "gpi-data";
    bool create_directory = true;
    // false: each commit is written to the kernel page cache with write(2).
    // This is durable against SIGKILL/process crash. Set true for fsync(2)
    // after every commit, which also survives host power loss.
    bool fsync_on_commit = false;
    bool fsync_on_checkpoint = true;
    // WAL size in bytes since the last snapshot triggers a checkpoint.
    // Zero disables automatic checkpoints.
    std::uint64_t checkpoint_bytes_threshold = kDefaultCheckpointBytes;
};

struct Stats {
    std::uint64_t vertices = 0;
    std::uint64_t properties = 0;
    std::uint64_t index_keys = 0;
    std::uint64_t index_postings = 0;
    std::uint64_t committed_batches = 0;
    std::uint64_t committed_mutations = 0;
    std::uint64_t wal_bytes = 0;
    std::uint64_t checkpoints = 0;
};

struct IndexEntry {
    std::string key;
    Value value;
    std::vector<VertexId> vertices;
};

struct Mutation {
    enum class Type : std::uint8_t {
        Put = 1,
        EraseProperty = 2,
        EraseVertex = 3,
    };

    Type type = Type::Put;
    VertexId vertex = 0;
    std::string key;
    Value value;
};

// One atomic logical batch. All mutations are stored in one WAL frame and are
// applied to the primary table and secondary index under one commit critical
// section. A crash leaves either the complete batch or no visible batch after
// recovery.
class WriteBatch {
public:
    WriteBatch() = default;
    ~WriteBatch() = default;
    WriteBatch(const WriteBatch&) = default;
    WriteBatch& operator=(const WriteBatch&) = default;
    WriteBatch(WriteBatch&&) noexcept = default;
    WriteBatch& operator=(WriteBatch&&) noexcept = default;

    void put(VertexId vertex, std::string key, Value value) {
        mutations_.push_back(Mutation{Mutation::Type::Put, vertex, std::move(key), std::move(value)});
    }

    void put(VertexId vertex, std::string key, std::string_view value) {
        put(vertex, std::move(key), Value(std::string(value)));
    }

    void eraseProperty(VertexId vertex, std::string key) {
        mutations_.push_back(
            Mutation{Mutation::Type::EraseProperty, vertex, std::move(key), Value()});
    }

    void eraseVertex(VertexId vertex) {
        mutations_.push_back(
            Mutation{Mutation::Type::EraseVertex, vertex, std::string{}, Value()});
    }

    bool empty() const noexcept { return mutations_.empty(); }
    std::size_t size() const noexcept { return mutations_.size(); }
    void clear() noexcept { mutations_.clear(); }
    const std::vector<Mutation>& mutations() const noexcept { return mutations_; }

private:
    std::vector<Mutation> mutations_;
};

class Index {
public:
    static std::unique_ptr<Index> open(const Config& config);
    ~Index();

    Index(const Index&) = delete;
    Index& operator=(const Index&) = delete;
    Index(Index&&) = delete;
    Index& operator=(Index&&) = delete;

    bool put(VertexId vertex, std::string key, Value value);
    bool put(VertexId vertex, std::string key, std::string_view value) {
        return put(vertex, std::move(key), Value(std::string(value)));
    }

    // Returns true when an existing property/vertex was removed.
    bool eraseProperty(VertexId vertex, std::string key);
    bool eraseVertex(VertexId vertex);
    std::size_t commit(WriteBatch& batch);

    bool get(VertexId vertex, const std::string& key, Value& output) const;
    bool hasVertex(VertexId vertex) const;
    PropertyMap properties(VertexId vertex) const;
    std::vector<VertexId> vertices() const;

    // Returns all vertices having key == value. The result is sorted.
    std::vector<VertexId> find(const std::string& key, const Value& value) const;
    std::vector<VertexId> find(const std::string& key, std::string_view value) const;

    // Full secondary-index snapshot, primarily useful for diagnostics and
    // consistency verification.
    std::vector<IndexEntry> indexEntries() const;

    Stats stats() const;
    void checkpoint();
    void sync();
    void close();

private:
    Index();

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace gpi
