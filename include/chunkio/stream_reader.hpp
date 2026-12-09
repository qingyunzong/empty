#ifndef CHUNKIO_STREAM_READER_HPP
#define CHUNKIO_STREAM_READER_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <span>
#include <type_traits>
#include <vector>

namespace chunkio {

enum class Error {
    None,
    NeedData,
    OutOfContainer,
    InvalidPadding,
    TooDeep,
    UnclosedContainer,
    PositionOverflow,
};

struct Status {
    Error error = Error::None;
    std::uint64_t stream_position = 0;

    [[nodiscard]] bool ok() const noexcept { return error == Error::None; }
    explicit operator bool() const noexcept { return ok(); }
};

template <typename T>
struct Result {
    T value{};
    Status status{};

    [[nodiscard]] bool ok() const noexcept { return status.ok(); }
    explicit operator bool() const noexcept { return status.ok(); }
};

struct ChunkHeader {
    std::uint32_t id = 0;
    std::uint64_t payload_size = 0;
};

struct Frame {
    std::uint64_t remaining = 0;
};

class StreamReader {
public:
    static constexpr std::size_t kDefaultMaxDepth = 64;

    explicit StreamReader(std::size_t max_depth = kDefaultMaxDepth)
        : max_depth_(max_depth) {}

    StreamReader(const StreamReader&) = delete;
    StreamReader& operator=(const StreamReader&) = delete;

    void feedZeroCopy(std::span<const std::byte> bytes) {
        if (!bytes.empty()) {
            segments_.emplace_back(Segment{bytes.data(), bytes.size(), 0});
            buffered_ += bytes.size();
        }
    }

    void feedCopy(const void* data, std::size_t size) {
        if (size == 0) {
            return;
        }
        const auto* begin = static_cast<const std::byte*>(data);
        storage_.emplace_back(begin, begin + size);
        const auto& block = storage_.back();
        segments_.emplace_back(Segment{block.data(), block.size(), 0});
        buffered_ += size;
    }

    void reset() {
        segments_.clear();
        storage_.clear();
        frames_.clear();
        buffered_ = 0;
        position_ = 0;
    }

    [[nodiscard]] std::size_t bufferedBytes() const noexcept { return buffered_; }
    [[nodiscard]] std::uint64_t streamPosition() const noexcept { return position_; }
    [[nodiscard]] std::size_t containerDepth() const noexcept { return frames_.size(); }
    [[nodiscard]] std::size_t maxDepth() const noexcept { return max_depth_; }

    [[nodiscard]] bool eof() const noexcept {
        return buffered_ == 0 && containerRemaining() == 0;
    }

    [[nodiscard]] std::uint64_t containerRemaining() const noexcept {
        if (frames_.empty()) {
            return std::numeric_limits<std::uint64_t>::max();
        }
        return frames_.back().remaining;
    }

    [[nodiscard]] Result<std::uint8_t> readByte() {
        std::byte out{};
        Status status = readBytes(std::span<std::byte>(&out, 1));
        return Result<std::uint8_t>{static_cast<std::uint8_t>(out), status};
    }

    [[nodiscard]] Status readBytes(std::span<std::byte> destination) {
        std::byte* cursor = destination.data();
        return consume(destination.size(),
                       [&](std::span<const std::byte> src) {
                           std::memcpy(cursor, src.data(), src.size());
                           cursor += src.size();
                       });
    }

    [[nodiscard]] Result<std::vector<std::byte>> readBytes(std::size_t size) {
        std::vector<std::byte> out(size);
        Status status = readBytes(std::span<std::byte>(out));
        return Result<std::vector<std::byte>>{std::move(out), status};
    }

    [[nodiscard]] Status skip(std::uint64_t count) {
        return consume(count, [](std::span<const std::byte>) {});
    }

    template <typename T>
    [[nodiscard]] Result<T> readIntegerLE() {
        static_assert(std::is_unsigned_v<T>);
        std::array<std::byte, sizeof(T)> raw{};
        Status status = readBytes(std::span<std::byte>(raw));
        if (!status.ok()) {
            return Result<T>{T{}, status};
        }
        T value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            const auto byte = static_cast<T>(static_cast<std::uint8_t>(raw[i]));
            const auto shift = static_cast<unsigned>(8U * i);
            value = static_cast<T>(value | static_cast<T>(byte << shift));
        }
        return Result<T>{value, status};
    }

    template <typename T>
    [[nodiscard]] Result<T> readIntegerBE() {
        static_assert(std::is_unsigned_v<T>);
        std::array<std::byte, sizeof(T)> raw{};
        Status status = readBytes(std::span<std::byte>(raw));
        if (!status.ok()) {
            return Result<T>{T{}, status};
        }
        T value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            const auto byte = static_cast<T>(static_cast<std::uint8_t>(raw[i]));
            const auto shift =
                static_cast<unsigned>(8U * (sizeof(T) - 1U - i));
            value = static_cast<T>(value | static_cast<T>(byte << shift));
        }
        return Result<T>{value, status};
    }

    [[nodiscard]] Result<std::uint16_t> readU16LE() { return readIntegerLE<std::uint16_t>(); }
    [[nodiscard]] Result<std::uint32_t> readU32LE() { return readIntegerLE<std::uint32_t>(); }
    [[nodiscard]] Result<std::uint64_t> readU64LE() { return readIntegerLE<std::uint64_t>(); }
    [[nodiscard]] Result<std::uint16_t> readU16BE() { return readIntegerBE<std::uint16_t>(); }
    [[nodiscard]] Result<std::uint32_t> readU32BE() { return readIntegerBE<std::uint32_t>(); }
    [[nodiscard]] Result<std::uint64_t> readU64BE() { return readIntegerBE<std::uint64_t>(); }

    [[nodiscard]] Result<ChunkHeader> readChunkHeader() {
        if (containerRemaining() < 8) {
            return fail<ChunkHeader>(Error::OutOfContainer);
        }
        if (buffered_ < 8) {
            return fail<ChunkHeader>(Error::NeedData);
        }
        std::array<std::byte, 8> raw{};
        Status status = readBytes(std::span<std::byte>(raw));
        if (!status.ok()) {
            return Result<ChunkHeader>{ChunkHeader{}, status};
        }
        const auto decode = [&](std::size_t offset) {
            std::uint32_t value = 0;
            for (std::size_t i = 0; i < 4U; ++i) {
                value |= static_cast<std::uint32_t>(
                             static_cast<std::uint8_t>(raw[offset + i]))
                         << (8U * i);
            }
            return value;
        };
        const std::uint32_t id = decode(0);
        const std::uint32_t size = decode(4);
        return Result<ChunkHeader>{ChunkHeader{id, size}, status};
    }

    [[nodiscard]] Status beginContainer(std::uint64_t payload_size,
                                        bool expect_trailing_pad) {
        if (frames_.size() >= max_depth_) {
            return fail(Error::TooDeep);
        }
        const std::uint64_t pad = expect_trailing_pad ? (payload_size & 1U) : 0U;
        std::uint64_t physical = 0;
        if (!checkedAdd(payload_size, pad, physical) ||
            physical > containerRemaining()) {
            return fail(Error::OutOfContainer);
        }
        frames_.push_back(Frame{physical});
        return Status{Error::None, position_};
    }

    [[nodiscard]] Status endContainer() {
        if (frames_.empty()) {
            return fail(Error::UnclosedContainer);
        }
        if (frames_.back().remaining != 0) {
            return fail(Error::UnclosedContainer);
        }
        frames_.pop_back();
        return Status{Error::None, position_};
    }

    [[nodiscard]] Status alignEven(bool verify_pad_byte = true) {
        if ((position_ & 1U) == 0U) {
            return Status{Error::None, position_};
        }
        if (containerRemaining() < 1) {
            return fail(Error::OutOfContainer);
        }
        if (buffered_ < 1) {
            return fail(Error::NeedData);
        }
        if (verify_pad_byte) {
            auto pad = readByte();
            if (!pad.ok()) {
                return pad.status;
            }
            if (pad.value != 0U) {
                return fail(Error::InvalidPadding);
            }
            return pad.status;
        }
        return skip(1);
    }

    [[nodiscard]] Status endContainerAligned(bool verify_pad_byte = true) {
        if (!frames_.empty() && frames_.back().remaining != 0U) {
            Status aligned = alignEven(verify_pad_byte);
            if (!aligned.ok()) {
                return aligned;
            }
        }
        return endContainer();
    }

    [[nodiscard]] Status discardContainerRemainder() {
        if (frames_.empty()) {
            return fail(Error::UnclosedContainer);
        }
        const std::uint64_t left = frames_.back().remaining;
        return skip(left);
    }

private:
    struct Segment {
        const std::byte* data = nullptr;
        std::size_t size = 0;
        std::size_t offset = 0;
    };

    [[nodiscard]] Status fail(Error error) const noexcept {
        return Status{error, position_};
    }

    template <typename T>
    [[nodiscard]] Result<T> fail(Error error) const noexcept {
        return Result<T>{T{}, Status{error, position_}};
    }

    static bool checkedAdd(std::uint64_t a, std::uint64_t b,
                           std::uint64_t& out) noexcept {
        if (a > std::numeric_limits<std::uint64_t>::max() - b) {
            return false;
        }
        out = a + b;
        return true;
    }

    template <typename Sink>
    Status consume(std::uint64_t count, Sink&& sink) {
        if (count == 0) {
            return Status{Error::None, position_};
        }
        if (count > containerRemaining()) {
            return fail(Error::OutOfContainer);
        }
        if (count > std::numeric_limits<std::uint64_t>::max() - position_) {
            return fail(Error::PositionOverflow);
        }
        if (static_cast<std::uint64_t>(buffered_) < count) {
            return fail(Error::NeedData);
        }

        std::uint64_t wanted = count;
        while (wanted > 0U) {
            Segment& seg = segments_.front();
            const std::size_t available = seg.size - seg.offset;
            const std::size_t take = static_cast<std::size_t>(
                std::min<std::uint64_t>(available, wanted));
            sink(std::span<const std::byte>(seg.data + seg.offset, take));
            seg.offset += take;
            buffered_ -= take;
            wanted -= take;
            position_ += take;
            for (Frame& frame : frames_) {
                frame.remaining -= take;
            }
            if (seg.offset == seg.size) {
                segments_.pop_front();
            }
        }

        return Status{Error::None, position_};
    }

    std::deque<Segment> segments_;
    std::deque<std::vector<std::byte>> storage_;
    std::deque<Frame> frames_;
    std::size_t buffered_ = 0;
    std::uint64_t position_ = 0;
    std::size_t max_depth_;
};

constexpr std::uint32_t fourCc(char a, char b, char c, char d) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(a))
         | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(b)) << 8U)
         | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(c)) << 16U)
         | (static_cast<std::uint32_t>(static_cast<std::uint8_t>(d)) << 24U);
}

inline const char* toString(Error error) noexcept {
    switch (error) {
        case Error::None: return "None";
        case Error::NeedData: return "NeedData";
        case Error::OutOfContainer: return "OutOfContainer";
        case Error::InvalidPadding: return "InvalidPadding";
        case Error::TooDeep: return "TooDeep";
        case Error::UnclosedContainer: return "UnclosedContainer";
        case Error::PositionOverflow: return "PositionOverflow";
    }
    return "Unknown";
}

}  // namespace chunkio

#endif
