#include "zstd_lite/bitstream.hpp"

#include <cstdint>

namespace zstd_lite {
namespace bits {

void ForwardBitWriter::write(std::uint32_t value, unsigned count) {
    if (count == 0) {
        return;
    }
    const std::uint64_t mask =
        count >= 32 ? 0xFFFFFFFFULL : ((std::uint64_t{1} << count) - 1U);
    buffer_ |= (static_cast<std::uint64_t>(value) & mask) << buffered_;
    buffered_ += count;
    while (buffered_ >= 8) {
        bytes_.push_back(static_cast<std::uint8_t>(buffer_ & 0xFFU));
        buffer_ >>= 8;
        buffered_ -= 8;
    }
}

void ForwardBitWriter::flush() {
    if (buffered_ != 0) {
        bytes_.push_back(static_cast<std::uint8_t>(buffer_ & 0xFFU));
        buffer_ = 0;
        buffered_ = 0;
    }
}

std::vector<std::uint8_t> ForwardBitWriter::take() {
    flush();
    std::vector<std::uint8_t> result;
    result.swap(bytes_);
    return result;
}

bool ForwardBitReader::peek(unsigned count, std::uint32_t& value) const {
    if (count > 32) {
        return false;
    }
    const std::size_t end_bit = bit_position_ + count;
    if (end_bit > size_ * 8U) {
        return false;
    }
    const std::size_t byte_position = bit_position_ / 8U;
    const unsigned shift = static_cast<unsigned>(bit_position_ % 8U);
    const std::size_t bytes_needed = (shift + count + 7U) / 8U;
    std::uint64_t accumulator = 0;
    for (std::size_t i = 0; i < bytes_needed; ++i) {
        accumulator |= static_cast<std::uint64_t>(data_[byte_position + i])
                       << (8U * i);
    }
    const std::uint64_t mask =
        count >= 32 ? 0xFFFFFFFFULL : ((std::uint64_t{1} << count) - 1U);
    value = static_cast<std::uint32_t>((accumulator >> shift) & mask);
    return true;
}

bool ForwardBitReader::read(unsigned count, std::uint32_t& value) {
    if (!peek(count, value)) {
        return false;
    }
    bit_position_ += count;
    return true;
}

bool ForwardBitReader::skip(unsigned count) {
    if (bit_position_ + count > size_ * 8U) {
        return false;
    }
    bit_position_ += count;
    return true;
}

void BackwardBitWriter::write(std::uint32_t value, unsigned count) {
    for (unsigned i = count; i > 0; --i) {
        bits_.push_back(static_cast<std::uint8_t>((value >> (i - 1U)) & 1U));
    }
}

std::vector<std::uint8_t> BackwardBitWriter::finish() const {
    const std::size_t total = bits_.size();
    const std::size_t tail_bits = total % 8U;
    const std::size_t full_bytes = (total - tail_bits) / 8U;
    std::vector<std::uint8_t> result(full_bytes + 1U, 0);

    std::uint8_t tail = static_cast<std::uint8_t>(1U << tail_bits);
    for (std::size_t i = 0; i < tail_bits; ++i) {
        if (bits_[i] != 0) {
            tail |= static_cast<std::uint8_t>(1U << (tail_bits - 1U - i));
        }
    }
    result[full_bytes] = tail;

    for (std::size_t chunk = 0; chunk < full_bytes; ++chunk) {
        std::uint8_t byte = 0;
        for (std::size_t j = 0; j < 8U; ++j) {
            if (bits_[tail_bits + 8U * chunk + j] != 0) {
                byte |= static_cast<std::uint8_t>(1U << (7U - j));
            }
        }
        result[full_bytes - 1U - chunk] = byte;
    }
    return result;
}

bool BackwardBitReader::init(const std::uint8_t* data, std::size_t last_index,
                             std::size_t start_index, Error* error) {
    data_ = data;
    index_ = last_index;
    start_ = start_index;
    error_ = error;
    if (last_index >= start_index) {
        // Nothing to read: caller will notice remaining_bits() == 0.
        const std::uint8_t final_byte = data[last_index];
        if (final_byte == 0) {
            if (error_ != nullptr) {
                error_->set("backward bitstream has zero sentinel byte", last_index);
            }
            return false;
        }
        std::size_t highest = 7U;
        while ((final_byte & (static_cast<std::uint8_t>(1U) << highest)) == 0) {
            highest -= 1U;
        }
        buffer_ = static_cast<std::uint64_t>(final_byte);
        buffered_ = highest;
        return true;
    }
    if (error_ != nullptr) {
        error_->set("backward bitstream range is empty", last_index);
    }
    return false;
}

bool BackwardBitReader::fetch(unsigned count) {
    while (buffered_ < count) {
        if (index_ <= start_) {
            if (error_ != nullptr) {
                error_->set("truncated backward bitstream", index_);
            }
            return false;
        }
        index_ -= 1U;
        buffer_ = (buffer_ << 8) | static_cast<std::uint64_t>(data_[index_]);
        buffered_ += 8U;
    }
    return true;
}

bool BackwardBitReader::read(unsigned count, std::uint32_t& value) {
    if (count > 32) {
        if (error_ != nullptr) {
            error_->set("invalid backward bit read width", index_);
        }
        return false;
    }
    if (!fetch(count)) {
        return false;
    }
    buffered_ -= count;
    const std::uint64_t mask =
        count >= 32 ? 0xFFFFFFFFULL : ((std::uint64_t{1} << count) - 1U);
    value = static_cast<std::uint32_t>((buffer_ >> buffered_) & mask);
    return true;
}

bool BackwardBitReader::ensure(unsigned count) {
    return fetch(count);
}

std::uint32_t BackwardBitReader::peek(unsigned count) const {
    if (count > 32U || count > buffered_) {
        return 0;
    }
    const std::uint64_t mask =
        count >= 32U ? 0xFFFFFFFFULL : ((std::uint64_t{1} << count) - 1U);
    return static_cast<std::uint32_t>((buffer_ >> (buffered_ - count)) & mask);
}

void BackwardBitReader::consume(unsigned count) {
    if (count <= buffered_) {
        buffered_ -= count;
    } else {
        buffered_ = 0;
    }
}

}  // namespace bits
}  // namespace zstd_lite
