#ifndef ZSTD_LITE_BITSTREAM_HPP
#define ZSTD_LITE_BITSTREAM_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

#include "zstd_lite/common.hpp"

namespace zstd_lite {
namespace bits {

// Forward, least-significant-bit-first writer used by FSE table headers.
class ForwardBitWriter {
public:
    void write(std::uint32_t value, unsigned count);
    void flush();
    const std::vector<std::uint8_t>& bytes() const { return bytes_; }
    std::vector<std::uint8_t> take();

private:
    std::vector<std::uint8_t> bytes_;
    std::uint64_t buffer_ = 0;
    unsigned buffered_ = 0;
};

// Forward, least-significant-bit-first reader.
class ForwardBitReader {
public:
    ForwardBitReader(const std::uint8_t* data, std::size_t size)
        : data_(data), size_(size) {}

    bool peek(unsigned count, std::uint32_t& value) const;
    bool read(unsigned count, std::uint32_t& value);
    bool skip(unsigned count);
    std::size_t bit_position() const { return bit_position_; }
    std::size_t byte_position() const { return (bit_position_ + 7U) / 8U; }

private:
    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t bit_position_ = 0;
};

// Backward bitstream writer. Bits are appended in decode order; finish()
// builds the byte stream whose final byte carries the mandatory sentinel.
class BackwardBitWriter {
public:
    void write(std::uint32_t value, unsigned count);
    void append_bit(std::uint8_t bit) { bits_.push_back(bit); }
    std::size_t size_bits() const { return bits_.size(); }
    std::vector<std::uint8_t> finish() const;

private:
    std::vector<std::uint8_t> bits_;
};

// Backward bitstream reader: starts at the highest set bit of the final byte
// (the sentinel) and reads bits toward lower addresses.
class BackwardBitReader {
public:
    bool init(const std::uint8_t* data, std::size_t last_index,
              std::size_t start_index, Error* error);
    bool read(unsigned count, std::uint32_t& value);
    bool ensure(unsigned count);
    std::uint32_t peek(unsigned count) const;
    void consume(unsigned count);
    std::size_t remaining_bits() const { return buffered_; }
    std::size_t current_index() const { return index_; }

private:
    bool fetch(unsigned count);

    const std::uint8_t* data_ = nullptr;
    std::size_t index_ = 0;
    std::size_t start_ = 0;
    std::uint64_t buffer_ = 0;
    std::size_t buffered_ = 0;
    Error* error_ = nullptr;
};

}  // namespace bits
}  // namespace zstd_lite

#endif
