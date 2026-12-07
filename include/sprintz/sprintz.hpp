#ifndef SPRINTZ_SPRINTZ_HPP
#define SPRINTZ_SPRINTZ_HPP

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace sprintz {

inline constexpr char kFrameMagic[4] = {'S', 'P', 'Z', '1'};
inline constexpr char kColumnMagic[4] = {'S', 'P', 'Z', 'C'};
inline constexpr std::uint8_t kFormatVersion = 1;

enum class DataType : std::uint8_t {
    Int16 = 0,
    Int32 = 1,
};

enum class PredictorKind : std::uint8_t {
    Fire = 0,
    Delta = 1,
};

struct Options {
    PredictorKind predictor = PredictorKind::Fire;
    std::uint16_t checkpoint_microblocks = 16;
};

class SprintzError : public std::runtime_error {
public:
    explicit SprintzError(const std::string& message) : std::runtime_error(message) {}
    explicit SprintzError(const char* message) : std::runtime_error(message) {}
};

const char* version() noexcept;

template <class T>
struct TypeTraits;

template <>
struct TypeTraits<std::int16_t> {
    static constexpr DataType type = DataType::Int16;
    static constexpr unsigned max_residual_width = 18;
};

template <>
struct TypeTraits<std::int32_t> {
    static constexpr DataType type = DataType::Int32;
    static constexpr unsigned max_residual_width = 34;
};

inline constexpr std::uint8_t kRunMarker = 0x00;
inline constexpr std::uint8_t kTailMarker = 0xFE;
inline constexpr unsigned kMaxPackedWidth = 64;
inline constexpr std::uint8_t kMaxFireShift = 8;
inline constexpr std::uint16_t kDefaultCheckpointMicroblocks = 16;
inline constexpr std::size_t kHeaderSize = 24;

inline constexpr std::size_t checkpoint_entry_size(DataType data_type) noexcept {
    const std::size_t sample_bytes = data_type == DataType::Int16 ? 2U : 4U;
    return 8U + 4U + sample_bytes * 2U + 1U;
}

class ByteWriter {
public:
    ByteWriter() = default;
    explicit ByteWriter(std::size_t reserve_bytes) { bytes_.reserve(reserve_bytes); }

    std::size_t size() const noexcept { return bytes_.size(); }
    const std::vector<std::uint8_t>& data() const noexcept { return bytes_; }
    const std::uint8_t* bytes() const noexcept { return bytes_.data(); }
    std::vector<std::uint8_t> take() { return std::move(bytes_); }

    void reserve(std::size_t capacity) { bytes_.reserve(capacity); }

    void put_u8(std::uint8_t value) { bytes_.push_back(value); }

    void put_u16(std::uint16_t value) {
        put_u8(static_cast<std::uint8_t>(value & 0xFFu));
        put_u8(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
    }

    void put_u32(std::uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8) {
            put_u8(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
        }
    }

    void put_u64(std::uint64_t value) {
        for (int shift = 0; shift < 64; shift += 8) {
            put_u8(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
        }
    }

    void put_i64(std::int64_t value) {
        put_u64(static_cast<std::uint64_t>(value));
    }

    void put_bytes(const std::uint8_t* pointer, std::size_t length) {
        if (length == 0) {
            return;
        }
        if (pointer == nullptr) {
            throw SprintzError("sprintz: null byte source");
        }
        bytes_.insert(bytes_.end(), pointer, pointer + length);
    }

    void patch_u32(std::size_t offset, std::uint32_t value) {
        if (offset + 4 > bytes_.size()) {
            throw SprintzError("sprintz: writer patch out of range");
        }
        for (int shift = 0; shift < 32; shift += 8) {
            bytes_[offset + static_cast<std::size_t>(shift / 8)] =
                static_cast<std::uint8_t>((value >> shift) & 0xFFu);
        }
    }

    void patch_u64(std::size_t offset, std::uint64_t value) {
        if (offset + 8 > bytes_.size()) {
            throw SprintzError("sprintz: writer patch out of range");
        }
        for (int shift = 0; shift < 64; shift += 8) {
            bytes_[offset + static_cast<std::size_t>(shift / 8)] =
                static_cast<std::uint8_t>((value >> shift) & 0xFFu);
        }
    }

private:
    std::vector<std::uint8_t> bytes_;
};

class ByteReader {
public:
    ByteReader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

    std::size_t size() const noexcept { return size_; }
    std::size_t position() const noexcept { return position_; }
    std::size_t remaining() const noexcept { return size_ - position_; }

    void seek(std::size_t position) {
        if (position > size_) {
            throw SprintzError("sprintz: seek beyond packet");
        }
        position_ = position;
    }

    std::uint8_t read_u8() {
        require(1);
        return data_[position_++];
    }

    std::uint16_t read_u16() {
        require(2);
        std::uint16_t value = static_cast<std::uint16_t>(data_[position_]);
        value |= static_cast<std::uint16_t>(data_[position_ + 1]) << 8;
        position_ += 2;
        return value;
    }

    std::uint32_t read_u32() {
        require(4);
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            value |= static_cast<std::uint32_t>(data_[position_ + i]) << (8 * i);
        }
        position_ += 4;
        return value;
    }

    std::uint64_t read_u64() {
        require(8);
        std::uint64_t value = 0;
        for (int i = 0; i < 8; ++i) {
            value |= static_cast<std::uint64_t>(data_[position_ + i]) << (8 * i);
        }
        position_ += 8;
        return value;
    }

    std::int64_t read_i64() {
        return static_cast<std::int64_t>(read_u64());
    }

    const std::uint8_t* read_bytes(std::size_t length) {
        require(length);
        const std::uint8_t* result = data_ + position_;
        position_ += length;
        return result;
    }

private:
    void require(std::size_t length) const {
        if (length > size_ - position_) {
            throw SprintzError("sprintz: truncated packet");
        }
    }

    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t position_ = 0;
};

inline std::uint64_t zigzag_encode(std::int64_t value) noexcept {
    return (static_cast<std::uint64_t>(value) << 1) ^
           static_cast<std::uint64_t>(value >> 63);
}

inline std::int64_t zigzag_decode(std::uint64_t value) noexcept {
    return static_cast<std::int64_t>(value >> 1) ^
           -static_cast<std::int64_t>(value & 1ULL);
}

inline unsigned bit_width(std::uint64_t value) noexcept {
    unsigned width = 0;
    while (value != 0) {
        ++width;
        value >>= 1;
    }
    return width;
}

inline std::vector<std::uint8_t> pack_bit_values(const std::uint64_t* values,
                                                 std::size_t count,
                                                 unsigned width) {
    if (width == 0 || count == 0) {
        return {};
    }
    const std::size_t total_bits = count * static_cast<std::size_t>(width);
    std::vector<std::uint8_t> packed((total_bits + 7) / 8, 0);
    std::size_t bit_position = 0;
    for (std::size_t i = 0; i < count; ++i) {
        for (unsigned bit = 0; bit < width; ++bit) {
            if ((values[i] >> bit) & 1ULL) {
                packed[bit_position / 8] |=
                    static_cast<std::uint8_t>(1U << (bit_position % 8));
            }
            ++bit_position;
        }
    }
    return packed;
}

inline std::uint64_t unpack_bit_value(const std::uint8_t* data,
                                      std::size_t data_bytes,
                                      std::size_t bit_offset,
                                      unsigned width) {
    if (width == 0) {
        return 0;
    }
    if (bit_offset + width > data_bytes * 8U) {
        throw SprintzError("sprintz: packed value exceeds payload");
    }
    std::uint64_t value = 0;
    for (unsigned bit = 0; bit < width; ++bit) {
        const std::size_t bit_index = bit_offset + bit;
        if ((data[bit_index / 8] >> (bit_index % 8)) & 1U) {
            value |= 1ULL << bit;
        }
    }
    return value;
}

inline std::size_t pack_bit_block(const std::uint64_t* values,
                                 std::size_t count,
                                 unsigned width,
                                 std::uint8_t* output,
                                 std::size_t output_capacity) {
    if (width == 0 || count == 0) {
        return 0;
    }
    const std::size_t payload_bytes = (count * static_cast<std::size_t>(width) + 7U) / 8U;
    if (payload_bytes > output_capacity || count > 8 || width > kMaxPackedWidth) {
        throw SprintzError("sprintz: bit block output buffer is too small");
    }

    std::array<std::uint64_t, 8> words{};
    const std::uint64_t value_mask =
        width == 64 ? std::numeric_limits<std::uint64_t>::max() : ((1ULL << width) - 1ULL);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t bit_offset = i * width;
        const std::size_t word_index = bit_offset / 64U;
        const unsigned bit_in_word = static_cast<unsigned>(bit_offset % 64U);
        const std::uint64_t value = values[i] & value_mask;
        words[word_index] |= value << bit_in_word;
        if (bit_in_word != 0) {
            words[word_index + 1] |= value >> (64U - bit_in_word);
        }
    }
    for (std::size_t byte_index = 0; byte_index < payload_bytes; ++byte_index) {
        output[byte_index] =
            static_cast<std::uint8_t>(words[byte_index / 8U] >> (8U * (byte_index % 8U)));
    }
    return payload_bytes;
}

inline void unpack_bit_block(const std::uint8_t* payload,
                             std::size_t payload_bytes,
                             std::size_t count,
                             unsigned width,
                             std::uint64_t* values) {
    if (width == 0 || count == 0) {
        return;
    }
    std::array<std::uint64_t, 8> words{};
    const std::size_t word_count = (payload_bytes + 7U) / 8U;
    for (std::size_t word_index = 0; word_index < word_count && word_index < words.size();
         ++word_index) {
        std::uint64_t word = 0;
        const std::size_t copy_bytes = std::min<std::size_t>(8, payload_bytes - word_index * 8U);
        for (std::size_t byte_index = 0; byte_index < copy_bytes; ++byte_index) {
            word |= static_cast<std::uint64_t>(payload[word_index * 8U + byte_index])
                    << (8U * byte_index);
        }
        words[word_index] = word;
    }

    const std::uint64_t value_mask =
        width == 64 ? std::numeric_limits<std::uint64_t>::max() : ((1ULL << width) - 1ULL);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t bit_offset = i * width;
        const std::size_t word_index = bit_offset / 64U;
        const unsigned bit_in_word = static_cast<unsigned>(bit_offset % 64U);
        std::uint64_t value = words[word_index] >> bit_in_word;
        if (bit_in_word != 0 && word_index + 1 < words.size()) {
            value |= words[word_index + 1] << (64U - bit_in_word);
        }
        values[i] = value & value_mask;
    }
}

struct PredictorState {
    std::int64_t last = 0;
    std::int64_t previous_sample = 0;
    std::uint8_t shift = 1;
};

class SprintzPredictor {
public:
    explicit SprintzPredictor(PredictorKind kind) : kind_(kind) {
        if (kind_ == PredictorKind::Delta) {
            state_.shift = 0;
        }
    }

    std::int64_t predict() const {
        if (kind_ == PredictorKind::Delta) {
            return state_.last;
        }
        const std::int64_t previous_delta = state_.last - state_.previous_sample;
        const std::int64_t trend = arithmetic_floor_shift(previous_delta, state_.shift);
        return saturating_add(state_.last, trend);
    }

    void observe(std::int64_t value, std::int64_t residual) {
        const std::int64_t previous_last = state_.last;
        state_.last = value;
        if (kind_ == PredictorKind::Delta) {
            return;
        }

        const std::int64_t new_delta = value - previous_last;
        const std::uint64_t residual_magnitude = absolute_i64(residual);
        const std::uint64_t delta_magnitude = absolute_i64(new_delta);
        const std::uint64_t increase_threshold = std::max<std::uint64_t>(1, delta_magnitude / 2);
        const std::uint64_t decrease_threshold = std::max<std::uint64_t>(1, delta_magnitude / 8);

        if (residual_magnitude > increase_threshold) {
            if (state_.shift < kMaxFireShift) {
                ++state_.shift;
            }
        } else if (residual_magnitude < decrease_threshold && state_.shift > 0) {
            --state_.shift;
        }
        state_.previous_sample = previous_last;
    }

    PredictorState state() const noexcept { return state_; }

    void restore(const PredictorState& state) {
        state_ = state;
        if (kind_ == PredictorKind::Delta) {
            state_.shift = 0;
        }
    }

    static std::int64_t saturating_add_values(std::int64_t left, std::int64_t right) noexcept {
        return saturating_add(left, right);
    }

private:
    static std::uint64_t absolute_i64(std::int64_t value) noexcept {
        if (value >= 0) {
            return static_cast<std::uint64_t>(value);
        }
        return static_cast<std::uint64_t>(-(value + 1)) + 1ULL;
    }

    static std::int64_t saturating_add(std::int64_t left, std::int64_t right) noexcept {
        const std::int64_t max_value = std::numeric_limits<std::int64_t>::max();
        const std::int64_t min_value = std::numeric_limits<std::int64_t>::min();
        if (right > 0 && left > max_value - right) {
            return max_value;
        }
        if (right < 0 && left < min_value - right) {
            return min_value;
        }
        return left + right;
    }

    static std::int64_t arithmetic_floor_shift(std::int64_t value, std::uint8_t shift) noexcept {
        if (shift == 0) {
            return value;
        }
        if (shift >= 63) {
            return value < 0 ? -1 : 0;
        }
        if (value >= 0) {
            return value >> shift;
        }
        const std::uint64_t magnitude = absolute_i64(value);
        const std::uint64_t rounding = (1ULL << shift) - 1ULL;
        const std::uint64_t quotient = (magnitude + rounding) >> shift;
        if (quotient > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return std::numeric_limits<std::int64_t>::min();
        }
        return -static_cast<std::int64_t>(quotient);
    }

    PredictorKind kind_;
    PredictorState state_;
};

struct Checkpoint {
    std::uint64_t record_offset = 0;
    std::uint64_t row = 0;
    std::uint64_t run_skip_microblocks = 0;
    std::int64_t last = 0;
    std::int64_t previous_sample = 0;
    std::uint8_t shift = 1;

    PredictorState predictor_state() const noexcept {
        return PredictorState{last, previous_sample, shift};
    }
};

struct FrameInfo {
    DataType data_type = DataType::Int16;
    PredictorKind predictor = PredictorKind::Fire;
    std::uint64_t sample_count = 0;
    std::uint16_t checkpoint_microblocks = kDefaultCheckpointMicroblocks;
    std::uint32_t checkpoint_count = 0;
    std::size_t body_offset = 0;
    std::size_t checkpoint_entry_bytes = 0;
    std::vector<Checkpoint> checkpoints;
};

inline std::uint64_t microblock_sample_count(std::uint64_t microblock, std::uint64_t sample_count) {
    const std::uint64_t first_sample = microblock * 8ULL;
    if (first_sample >= sample_count) {
        return 0;
    }
    return std::min<std::uint64_t>(8, sample_count - first_sample);
}

inline FrameInfo read_frame_fixed_header(ByteReader& reader) {
    const std::uint8_t* magic = reader.read_bytes(4);
    if (std::memcmp(magic, kFrameMagic, sizeof(kFrameMagic)) != 0) {
        throw SprintzError("sprintz: bad frame magic");
    }

    FrameInfo info;
    const std::uint8_t version = reader.read_u8();
    if (version != kFormatVersion) {
        throw SprintzError("sprintz: unsupported format version");
    }

    info.data_type = static_cast<DataType>(reader.read_u8());
    if (info.data_type != DataType::Int16 && info.data_type != DataType::Int32) {
        throw SprintzError("sprintz: illegal data type");
    }

    info.predictor = static_cast<PredictorKind>(reader.read_u8());
    if (info.predictor != PredictorKind::Fire && info.predictor != PredictorKind::Delta) {
        throw SprintzError("sprintz: illegal predictor");
    }

    const std::uint8_t flags = reader.read_u8();
    if (flags != 0) {
        throw SprintzError("sprintz: unsupported frame flags");
    }

    info.sample_count = reader.read_u64();
    info.checkpoint_microblocks = reader.read_u16();
    info.checkpoint_count = reader.read_u32();
    const std::uint16_t reserved = reader.read_u16();
    if (reserved != 0) {
        throw SprintzError("sprintz: non-zero reserved header field");
    }

    if (info.checkpoint_microblocks == 0) {
        throw SprintzError("sprintz: checkpoint microblock count must be positive");
    }
    if (info.sample_count > std::numeric_limits<std::uint64_t>::max() - 7ULL) {
        throw SprintzError("sprintz: sample count overflow");
    }

    const std::uint64_t total_microblocks = (info.sample_count + 7ULL) / 8ULL;
    const std::uint64_t expected_checkpoints =
        (total_microblocks + info.checkpoint_microblocks - 1ULL) /
        info.checkpoint_microblocks;
    if (expected_checkpoints != info.checkpoint_count) {
        throw SprintzError("sprintz: checkpoint count mismatch");
    }

    info.checkpoint_entry_bytes = checkpoint_entry_size(info.data_type);
    const std::uint64_t body_offset =
        kHeaderSize +
        static_cast<std::uint64_t>(info.checkpoint_count) * info.checkpoint_entry_bytes;
    if (body_offset > reader.size()) {
        throw SprintzError("sprintz: truncated checkpoint directory");
    }
    info.body_offset = static_cast<std::size_t>(body_offset);
    return info;
}

inline Checkpoint read_checkpoint_entry(ByteReader& reader,
                                        const FrameInfo& info,
                                        std::uint32_t group) {
    Checkpoint checkpoint;
    checkpoint.record_offset = reader.read_u64();
    checkpoint.run_skip_microblocks = reader.read_u32();
    if (info.data_type == DataType::Int16) {
        checkpoint.last = static_cast<std::int64_t>(static_cast<std::int16_t>(reader.read_u16()));
        checkpoint.previous_sample =
            static_cast<std::int64_t>(static_cast<std::int16_t>(reader.read_u16()));
    } else {
        checkpoint.last = static_cast<std::int64_t>(static_cast<std::int32_t>(reader.read_u32()));
        checkpoint.previous_sample =
            static_cast<std::int64_t>(static_cast<std::int32_t>(reader.read_u32()));
    }
    checkpoint.shift = reader.read_u8();

    checkpoint.row = static_cast<std::uint64_t>(group) * info.checkpoint_microblocks * 8ULL;
    if (checkpoint.record_offset < info.body_offset ||
        checkpoint.record_offset >= reader.size()) {
        throw SprintzError("sprintz: checkpoint offset out of range");
    }
    if (checkpoint.shift > kMaxFireShift) {
        throw SprintzError("sprintz: illegal predictor shift");
    }
    const std::uint64_t group_first_microblock =
        static_cast<std::uint64_t>(group) * info.checkpoint_microblocks;
    if (checkpoint.run_skip_microblocks > group_first_microblock) {
        throw SprintzError("sprintz: illegal zero-run skip");
    }
    return checkpoint;
}

inline FrameInfo read_frame_header(ByteReader& reader) {
    FrameInfo info = read_frame_fixed_header(reader);

    info.checkpoints.reserve(info.checkpoint_count);
    for (std::uint32_t group = 0; group < info.checkpoint_count; ++group) {
        info.checkpoints.push_back(read_checkpoint_entry(reader, info, group));
    }

    if (reader.position() != info.body_offset) {
        throw SprintzError("sprintz: checkpoint directory size mismatch");
    }
    return info;
}

inline FrameInfo inspect_frame(const std::uint8_t* data, std::size_t size) {
    ByteReader reader(data, size);
    return read_frame_header(reader);
}

template <class T>
void check_type(const FrameInfo& info) {
    if (static_cast<std::uint8_t>(TypeTraits<T>::type) != static_cast<std::uint8_t>(info.data_type)) {
        throw SprintzError("sprintz: C++ sample type does not match frame data type");
    }
}

template <class T>
unsigned validate_width(std::uint8_t width, const FrameInfo& info) {
    check_type<T>(info);
    if (width == 0 || width > kMaxPackedWidth) {
        throw SprintzError("sprintz: illegal bit width");
    }
    if (width > TypeTraits<T>::max_residual_width) {
        throw SprintzError("sprintz: bit width exceeds supported sample range");
    }
    return width;
}

template <class T>
bool fits_sample_type(std::int64_t value) noexcept {
    return value >= static_cast<std::int64_t>(std::numeric_limits<T>::min()) &&
           value <= static_cast<std::int64_t>(std::numeric_limits<T>::max());
}

template <class T, class Emit>
void decode_zero_microblock(SprintzPredictor& predictor,
                            std::uint64_t microblock,
                            std::uint64_t sample_count,
                            std::uint64_t begin_row,
                            std::uint64_t end_row,
                            Emit emit) {
    const std::uint64_t count = microblock_sample_count(microblock, sample_count);
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::int64_t reconstructed = predictor.predict();
        if (!fits_sample_type<T>(reconstructed)) {
            throw SprintzError("sprintz: decoded sample is out of type range");
        }
        const T value = static_cast<T>(reconstructed);
        predictor.observe(static_cast<std::int64_t>(value), 0);
        const std::uint64_t row = microblock * 8ULL + i;
        if (row >= begin_row && row < end_row) {
            emit(value);
        }
    }
}

template <class T, class Emit>
void decode_data_record(std::uint8_t marker,
                        ByteReader& reader,
                        const FrameInfo& info,
                        std::uint64_t microblock,
                        std::uint64_t begin_row,
                        std::uint64_t end_row,
                        SprintzPredictor& predictor,
                        Emit emit) {
    unsigned width = 0;
    std::uint64_t count = 8;

    if (marker == kTailMarker) {
        width = reader.read_u8();
        count = reader.read_u8();
        const std::uint64_t expected = microblock_sample_count(microblock, info.sample_count);
        if (count < 1 || count > 7 || count != expected || expected >= 8) {
            throw SprintzError("sprintz: invalid tail microblock header");
        }
    } else {
        width = marker;
        if (microblock_sample_count(microblock, info.sample_count) != 8) {
            throw SprintzError("sprintz: full-width block used for partial microblock");
        }
    }

    validate_width<T>(static_cast<std::uint8_t>(width), info);
    const std::size_t payload_bytes = (count * width + 7U) / 8U;
    const std::uint8_t* payload = reader.read_bytes(payload_bytes);
    std::array<std::uint64_t, 8> packed_values{};
    unpack_bit_block(payload, payload_bytes, count, width, packed_values.data());

    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t zigzag = packed_values[static_cast<std::size_t>(i)];
        const std::int64_t residual = zigzag_decode(zigzag);
        const std::int64_t predicted = predictor.predict();
        const std::int64_t reconstructed =
            SprintzPredictor::saturating_add_values(predicted, residual);
        if (!fits_sample_type<T>(reconstructed)) {
            throw SprintzError("sprintz: decoded sample is out of type range");
        }
        const T value = static_cast<T>(reconstructed);
        predictor.observe(static_cast<std::int64_t>(value), residual);
        const std::uint64_t row = microblock * 8ULL + i;
        if (row >= begin_row && row < end_row) {
            emit(value);
        }
    }
}

template <class T>
std::vector<T> decode(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr && size != 0) {
        throw SprintzError("sprintz: null packet");
    }
    ByteReader reader(data, size);
    const FrameInfo info = read_frame_header(reader);
    check_type<T>(info);

    std::vector<T> output;
    output.reserve(static_cast<std::size_t>(info.sample_count));
    auto emit_all = [&output](T value) { output.push_back(value); };

    SprintzPredictor predictor(info.predictor);
    if (!info.checkpoints.empty()) {
        predictor.restore(info.checkpoints.front().predictor_state());
    }

    const std::uint64_t total_microblocks = (info.sample_count + 7ULL) / 8ULL;
    std::uint64_t microblock = 0;
    while (microblock < total_microblocks) {
        const std::uint8_t marker = reader.read_u8();
        if (marker == kRunMarker) {
            const std::uint32_t run_count = reader.read_u32();
            if (run_count == 0 || microblock + run_count > total_microblocks) {
                throw SprintzError("sprintz: zero-run count overflow");
            }
            for (std::uint32_t i = 0; i < run_count; ++i) {
                decode_zero_microblock<T>(predictor, microblock + i, info.sample_count,
                                          0, info.sample_count, emit_all);
            }
            microblock += run_count;
        } else if (marker == kTailMarker ||
                   (marker >= 1 && marker <= static_cast<std::uint8_t>(kMaxPackedWidth))) {
            decode_data_record<T>(marker, reader, info, microblock,
                                  0, info.sample_count, predictor, emit_all);
            ++microblock;
        } else {
            throw SprintzError("sprintz: invalid block marker or bit width");
        }
    }

    if (reader.remaining() != 0) {
        throw SprintzError("sprintz: trailing bytes after Sprintz frame");
    }
    if (output.size() != static_cast<std::size_t>(info.sample_count)) {
        throw SprintzError("sprintz: decoded sample count mismatch");
    }
    return output;
}

template <class T, class Emit>
void decode_checkpoint_group(ByteReader& reader,
                             const FrameInfo& info,
                             std::uint32_t group,
                             const Checkpoint& checkpoint,
                             std::uint64_t begin_row,
                             std::uint64_t end_row,
                             Emit emit) {
    if (reader.position() != checkpoint.record_offset) {
        throw SprintzError("sprintz: checkpoint seek mismatch");
    }

    SprintzPredictor predictor(info.predictor);
    predictor.restore(checkpoint.predictor_state());

    const std::uint64_t first_microblock =
        static_cast<std::uint64_t>(group) * info.checkpoint_microblocks;
    const std::uint64_t total_microblocks = (info.sample_count + 7ULL) / 8ULL;
    const std::uint64_t group_microblocks =
        std::min<std::uint64_t>(info.checkpoint_microblocks,
                                 total_microblocks - first_microblock);
    std::uint64_t processed = 0;

    const std::uint8_t marker = reader.read_u8();
    if (marker == kRunMarker) {
        const std::uint32_t run_total = reader.read_u32();
        if (run_total == 0) {
            throw SprintzError("sprintz: zero-run count overflow");
        }
        if (checkpoint.run_skip_microblocks >= run_total ||
            checkpoint.run_skip_microblocks > first_microblock) {
            throw SprintzError("sprintz: checkpoint/run mapping mismatch");
        }
        const std::uint64_t run_start = first_microblock - checkpoint.run_skip_microblocks;
        if (run_start + run_total > total_microblocks) {
            throw SprintzError("sprintz: zero-run count overflow");
        }

        const std::uint64_t available_from_checkpoint = run_total - checkpoint.run_skip_microblocks;
        const std::uint64_t take = std::min(group_microblocks, available_from_checkpoint);
        for (std::uint64_t i = 0; i < take; ++i) {
            decode_zero_microblock<T>(predictor, first_microblock + i, info.sample_count,
                                      begin_row, end_row, emit);
        }
        processed += take;
        if (processed == group_microblocks) {
            return;
        }
    } else if (marker == kTailMarker ||
               (marker >= 1 && marker <= static_cast<std::uint8_t>(kMaxPackedWidth))) {
        if (checkpoint.run_skip_microblocks != 0) {
            throw SprintzError("sprintz: checkpoint points to data block with run skip");
        }
        decode_data_record<T>(marker, reader, info, first_microblock,
                              begin_row, end_row, predictor, emit);
        processed = 1;
    } else {
        throw SprintzError("sprintz: invalid checkpoint record marker");
    }

    while (processed < group_microblocks) {
        const std::uint8_t next_marker = reader.read_u8();
        const std::uint64_t current_microblock = first_microblock + processed;
        if (next_marker == kRunMarker) {
            const std::uint32_t run_count = reader.read_u32();
            if (run_count == 0 || current_microblock + run_count > total_microblocks) {
                throw SprintzError("sprintz: zero-run count overflow");
            }
            const std::uint64_t remaining_in_group = group_microblocks - processed;
            const std::uint64_t take = std::min<std::uint64_t>(run_count, remaining_in_group);
            for (std::uint64_t i = 0; i < take; ++i) {
                decode_zero_microblock<T>(predictor, current_microblock + i,
                                          info.sample_count, begin_row, end_row, emit);
            }
            processed += take;
            if (take < static_cast<std::uint64_t>(run_count)) {
                return;
            }
        } else if (next_marker == kTailMarker ||
                   (next_marker >= 1 && next_marker <= static_cast<std::uint8_t>(kMaxPackedWidth))) {
            decode_data_record<T>(next_marker, reader, info, current_microblock,
                                  begin_row, end_row, predictor, emit);
            ++processed;
        } else {
            throw SprintzError("sprintz: invalid block marker or bit width");
        }
    }
}

template <class T>
std::vector<T> decode_range(const std::uint8_t* data,
                            std::size_t size,
                            std::size_t begin_row,
                            std::size_t end_row) {
    if (begin_row > end_row) {
        throw SprintzError("sprintz: invalid decode range");
    }
    if (data == nullptr && size != 0) {
        throw SprintzError("sprintz: null packet");
    }
    ByteReader header_reader(data, size);
    const FrameInfo info = read_frame_fixed_header(header_reader);
    check_type<T>(info);
    if (end_row > info.sample_count) {
        throw SprintzError("sprintz: decode range exceeds sample count");
    }
    if (begin_row == end_row) {
        return {};
    }

    std::vector<T> result;
    result.reserve(end_row - begin_row);
    auto emit = [&result](T value) { result.push_back(value); };

    const std::uint64_t rows_per_checkpoint_group =
        static_cast<std::uint64_t>(info.checkpoint_microblocks) * 8ULL;
    const std::uint64_t first_group =
        static_cast<std::uint64_t>(begin_row) / rows_per_checkpoint_group;
    const std::uint64_t last_group =
        (static_cast<std::uint64_t>(end_row) - 1ULL) / rows_per_checkpoint_group;

    for (std::uint64_t group = first_group; group <= last_group; ++group) {
        ByteReader directory_reader(data, size);
        const std::size_t directory_offset =
            kHeaderSize + static_cast<std::size_t>(group) * info.checkpoint_entry_bytes;
        directory_reader.seek(directory_offset);
        const Checkpoint checkpoint =
            read_checkpoint_entry(directory_reader, info, static_cast<std::uint32_t>(group));

        ByteReader reader(data, size);
        reader.seek(checkpoint.record_offset);
        decode_checkpoint_group<T>(reader, info, static_cast<std::uint32_t>(group),
                                   checkpoint,
                                   static_cast<std::uint64_t>(begin_row),
                                   static_cast<std::uint64_t>(end_row), emit);
    }

    if (result.size() != end_row - begin_row) {
        throw SprintzError("sprintz: range decode length mismatch");
    }
    return result;
}

template <class T>
std::vector<std::uint8_t> encode_strided(const T* values,
                                         std::size_t count,
                                         std::size_t stride,
                                         Options options) {
    if (options.checkpoint_microblocks == 0) {
        throw SprintzError("sprintz: checkpoint microblock count must be positive");
    }
    if (stride == 0) {
        throw SprintzError("sprintz: stride must be positive");
    }
    if (count != 0 && values == nullptr) {
        throw SprintzError("sprintz: null input samples");
    }

    const std::uint16_t checkpoint_microblocks = options.checkpoint_microblocks;
    const std::uint64_t total_microblocks = (static_cast<std::uint64_t>(count) + 7ULL) / 8ULL;
    const std::uint64_t checkpoint_count64 =
        (total_microblocks + checkpoint_microblocks - 1ULL) / checkpoint_microblocks;
    if (checkpoint_count64 > std::numeric_limits<std::uint32_t>::max()) {
        throw SprintzError("sprintz: too many checkpoint groups");
    }
    const std::uint32_t checkpoint_count = static_cast<std::uint32_t>(checkpoint_count64);

    ByteWriter body;
    body.reserve(count * 4 + 64);
    std::vector<Checkpoint> checkpoints(checkpoint_count);
    SprintzPredictor predictor(options.predictor);

    std::uint64_t active_run_start = 0;
    std::uint64_t active_run_count = 0;
    std::size_t active_run_offset = 0;
    std::size_t run_count_field_offset = 0;

    for (std::uint64_t microblock = 0; microblock < total_microblocks; ++microblock) {
        const std::uint32_t group =
            static_cast<std::uint32_t>(microblock / checkpoint_microblocks);
        const bool group_start = microblock % checkpoint_microblocks == 0;
        if (group_start) {
            checkpoints[group].row = microblock * 8ULL;
            const PredictorState state = predictor.state();
            checkpoints[group].last = state.last;
            checkpoints[group].previous_sample = state.previous_sample;
            checkpoints[group].shift = state.shift;
        }

        const std::uint64_t sample_count = microblock_sample_count(microblock, count);
        std::array<std::uint64_t, 8> zigzag_values{};
        unsigned width = 0;
        for (std::uint64_t i = 0; i < sample_count; ++i) {
            const std::size_t logical_index =
                static_cast<std::size_t>(microblock * 8ULL + i);
            const T sample = values[logical_index * stride];
            const std::int64_t value = static_cast<std::int64_t>(sample);
            const std::int64_t predicted = predictor.predict();
            const std::int64_t residual = value - predicted;
            const std::uint64_t zigzag = zigzag_encode(residual);
            zigzag_values[static_cast<std::size_t>(i)] = zigzag;
            width = std::max(width, bit_width(zigzag));
            predictor.observe(value, residual);
        }

        if (width == 0) {
            if (active_run_count == 0) {
                active_run_start = microblock;
                active_run_offset = body.size();
                body.put_u8(kRunMarker);
                run_count_field_offset = body.size();
                body.put_u32(0);
            }
            ++active_run_count;
            if (active_run_count > std::numeric_limits<std::uint32_t>::max()) {
                throw SprintzError("sprintz: zero run is too long");
            }
            if (group_start) {
                checkpoints[group].record_offset = active_run_offset;
                checkpoints[group].run_skip_microblocks = microblock - active_run_start;
            }
            continue;
        }

        if (active_run_count != 0) {
            body.patch_u32(run_count_field_offset,
                           static_cast<std::uint32_t>(active_run_count));
            active_run_count = 0;
        }

        const std::size_t record_offset = body.size();
        if (width > kMaxPackedWidth ||
            width > TypeTraits<T>::max_residual_width) {
            throw SprintzError("sprintz: encoder produced an unsupported bit width");
        }

        if (sample_count == 8) {
            body.put_u8(static_cast<std::uint8_t>(width));
        } else {
            body.put_u8(kTailMarker);
            body.put_u8(static_cast<std::uint8_t>(width));
            body.put_u8(static_cast<std::uint8_t>(sample_count));
        }
        std::array<std::uint8_t, 64> packed_bytes{};
        const std::size_t packed_size = pack_bit_block(
            zigzag_values.data(), sample_count, width, packed_bytes.data(), packed_bytes.size());
        body.put_bytes(packed_bytes.data(), packed_size);

        if (group_start) {
            checkpoints[group].record_offset = record_offset;
            checkpoints[group].run_skip_microblocks = 0;
        }
    }

    if (active_run_count != 0) {
        body.patch_u32(run_count_field_offset,
                        static_cast<std::uint32_t>(active_run_count));
    }

    const std::size_t entry_bytes = checkpoint_entry_size(TypeTraits<T>::type);
    const std::uint64_t body_offset =
        kHeaderSize + static_cast<std::uint64_t>(checkpoint_count) * entry_bytes;
    ByteWriter frame;
    frame.reserve(static_cast<std::size_t>(body_offset) + body.size());
    frame.put_bytes(reinterpret_cast<const std::uint8_t*>(kFrameMagic), sizeof(kFrameMagic));
    frame.put_u8(kFormatVersion);
    frame.put_u8(static_cast<std::uint8_t>(TypeTraits<T>::type));
    frame.put_u8(static_cast<std::uint8_t>(options.predictor));
    frame.put_u8(0);
    frame.put_u64(static_cast<std::uint64_t>(count));
    frame.put_u16(checkpoint_microblocks);
    frame.put_u32(checkpoint_count);
    frame.put_u16(0);

    for (const Checkpoint& checkpoint : checkpoints) {
        frame.put_u64(checkpoint.record_offset + body_offset);
        frame.put_u32(static_cast<std::uint32_t>(checkpoint.run_skip_microblocks));
        if constexpr (std::is_same_v<T, std::int16_t>) {
            frame.put_u16(static_cast<std::uint16_t>(checkpoint.last));
            frame.put_u16(static_cast<std::uint16_t>(checkpoint.previous_sample));
        } else {
            frame.put_u32(static_cast<std::uint32_t>(checkpoint.last));
            frame.put_u32(static_cast<std::uint32_t>(checkpoint.previous_sample));
        }
        frame.put_u8(checkpoint.shift);
    }
    frame.put_bytes(body.bytes(), body.size());
    return frame.take();
}

template <class T>
std::vector<std::uint8_t> encode(const T* values, std::size_t count, Options options = {}) {
    return encode_strided<T>(values, count, 1, options);
}

template <class T>
std::vector<std::uint8_t> encode(const std::vector<T>& values, Options options = {}) {
    return encode<T>(values.data(), values.size(), options);
}

template <class T>
std::vector<T> decode(const std::vector<std::uint8_t>& packet) {
    return decode<T>(packet.data(), packet.size());
}

template <class T>
std::vector<T> decode_range(const std::vector<std::uint8_t>& packet,
                            std::size_t begin_row,
                            std::size_t end_row) {
    return decode_range<T>(packet.data(), packet.size(), begin_row, end_row);
}

struct ColumnDirectoryEntry {
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
};

struct ColumnBundleInfo {
    DataType data_type = DataType::Int16;
    PredictorKind predictor = PredictorKind::Fire;
    std::uint64_t rows = 0;
    std::uint32_t columns = 0;
    std::uint16_t checkpoint_microblocks = kDefaultCheckpointMicroblocks;
    std::vector<ColumnDirectoryEntry> entries;
    std::size_t header_size = 0;
};

inline ColumnBundleInfo read_column_bundle(const std::uint8_t* data, std::size_t size) {
    ByteReader reader(data, size);
    const std::uint8_t* magic = reader.read_bytes(4);
    if (std::memcmp(magic, kColumnMagic, sizeof(kColumnMagic)) != 0) {
        throw SprintzError("sprintz: bad column bundle magic");
    }
    const std::uint8_t version = reader.read_u8();
    if (version != kFormatVersion) {
        throw SprintzError("sprintz: unsupported column bundle version");
    }

    ColumnBundleInfo info;
    info.data_type = static_cast<DataType>(reader.read_u8());
    if (info.data_type != DataType::Int16 && info.data_type != DataType::Int32) {
        throw SprintzError("sprintz: illegal column data type");
    }
    info.predictor = static_cast<PredictorKind>(reader.read_u8());
    if (info.predictor != PredictorKind::Fire && info.predictor != PredictorKind::Delta) {
        throw SprintzError("sprintz: illegal column predictor");
    }
    if (reader.read_u8() != 0) {
        throw SprintzError("sprintz: unsupported column flags");
    }
    info.rows = reader.read_u64();
    info.columns = reader.read_u32();
    info.checkpoint_microblocks = reader.read_u16();
    if (reader.read_u16() != 0) {
        throw SprintzError("sprintz: non-zero column reserved field");
    }
    if (info.columns == 0 || info.checkpoint_microblocks == 0) {
        throw SprintzError("sprintz: invalid column bundle dimensions");
    }

    info.header_size = kHeaderSize + static_cast<std::size_t>(info.columns) * 16U;
    if (info.header_size > size) {
        throw SprintzError("sprintz: truncated column directory");
    }
    info.entries.resize(info.columns);
    for (std::uint32_t column = 0; column < info.columns; ++column) {
        ColumnDirectoryEntry& entry = info.entries[column];
        entry.offset = reader.read_u64();
        entry.length = reader.read_u64();
        if (entry.offset < info.header_size || entry.offset >= size ||
            entry.length > size - entry.offset) {
            throw SprintzError("sprintz: column directory entry out of range");
        }
    }
    return info;
}

template <class T>
std::vector<std::uint8_t> encode_interleaved(const T* values,
                                             std::size_t rows,
                                             std::size_t columns,
                                             Options options = {}) {
    if (columns == 0) {
        throw SprintzError("sprintz: column count must be positive");
    }
    if (rows != 0 && values == nullptr) {
        throw SprintzError("sprintz: null interleaved samples");
    }
    if (rows > std::numeric_limits<std::size_t>::max() / columns) {
        throw SprintzError("sprintz: interleaved dimensions overflow");
    }
    if (options.checkpoint_microblocks == 0) {
        throw SprintzError("sprintz: checkpoint microblock count must be positive");
    }

    std::vector<std::vector<std::uint8_t>> column_frames(columns);
    for (std::size_t column = 0; column < columns; ++column) {
        column_frames[column] = encode_strided<T>(values + column, rows, columns, options);
    }

    ByteWriter output;
    output.reserve(kHeaderSize + columns * 16U);
    output.put_bytes(reinterpret_cast<const std::uint8_t*>(kColumnMagic), sizeof(kColumnMagic));
    output.put_u8(kFormatVersion);
    output.put_u8(static_cast<std::uint8_t>(TypeTraits<T>::type));
    output.put_u8(static_cast<std::uint8_t>(options.predictor));
    output.put_u8(0);
    output.put_u64(static_cast<std::uint64_t>(rows));
    output.put_u32(static_cast<std::uint32_t>(columns));
    output.put_u16(options.checkpoint_microblocks);
    output.put_u16(0);

    const std::size_t directory_offset = output.size();
    for (std::size_t column = 0; column < columns; ++column) {
        output.put_u64(0);
        output.put_u64(0);
    }

    std::uint64_t current_offset = static_cast<std::uint64_t>(output.size());
    for (std::size_t column = 0; column < columns; ++column) {
        const std::size_t entry_offset = directory_offset + column * 16U;
        output.patch_u64(entry_offset, current_offset);
        output.patch_u64(entry_offset + 8U, column_frames[column].size());
        output.put_bytes(column_frames[column].data(), column_frames[column].size());
        current_offset += static_cast<std::uint64_t>(column_frames[column].size());
    }
    return output.take();
}

template <class T>
std::vector<T> decode_interleaved(const std::uint8_t* data, std::size_t size) {
    const ColumnBundleInfo info = read_column_bundle(data, size);
    if (static_cast<std::uint8_t>(TypeTraits<T>::type) !=
        static_cast<std::uint8_t>(info.data_type)) {
        throw SprintzError("sprintz: interleaved sample type does not match bundle");
    }
    if (info.rows > std::numeric_limits<std::size_t>::max() / info.columns) {
        throw SprintzError("sprintz: interleaved dimensions overflow");
    }

    std::vector<T> output(static_cast<std::size_t>(info.rows) * info.columns);
    for (std::uint32_t column = 0; column < info.columns; ++column) {
        const ColumnDirectoryEntry& entry = info.entries[column];
        const std::size_t frame_offset = static_cast<std::size_t>(entry.offset);
        const std::vector<T> column_values =
            decode<T>(data + frame_offset, static_cast<std::size_t>(entry.length));
        if (column_values.size() != static_cast<std::size_t>(info.rows)) {
            throw SprintzError("sprintz: interleaved column row count mismatch");
        }
        for (std::size_t row = 0; row < info.rows; ++row) {
            output[row * info.columns + column] = column_values[row];
        }
    }
    return output;
}

template <class T>
std::vector<T> decode_interleaved_column_range(const std::uint8_t* data,
                                               std::size_t size,
                                               std::size_t column,
                                               std::size_t begin_row,
                                               std::size_t end_row) {
    const ColumnBundleInfo info = read_column_bundle(data, size);
    if (column >= info.columns) {
        throw SprintzError("sprintz: interleaved column out of range");
    }
    if (static_cast<std::uint8_t>(TypeTraits<T>::type) !=
        static_cast<std::uint8_t>(info.data_type)) {
        throw SprintzError("sprintz: interleaved sample type does not match bundle");
    }
    const ColumnDirectoryEntry& entry = info.entries[column];
    return decode_range<T>(data + static_cast<std::size_t>(entry.offset),
                           static_cast<std::size_t>(entry.length),
                           begin_row, end_row);
}

template <class T>
std::vector<T> decode_interleaved_rows(const std::uint8_t* data,
                                       std::size_t size,
                                       std::size_t begin_row,
                                       std::size_t end_row) {
    const ColumnBundleInfo info = read_column_bundle(data, size);
    if (begin_row > end_row || end_row > info.rows) {
        throw SprintzError("sprintz: interleaved row range out of range");
    }
    if (static_cast<std::uint8_t>(TypeTraits<T>::type) !=
        static_cast<std::uint8_t>(info.data_type)) {
        throw SprintzError("sprintz: interleaved sample type does not match bundle");
    }

    const std::size_t row_count = end_row - begin_row;
    std::vector<T> result(row_count * info.columns);
    for (std::uint32_t column = 0; column < info.columns; ++column) {
        const std::vector<T> column_slice =
            decode_interleaved_column_range<T>(data, size, column, begin_row, end_row);
        for (std::size_t row = 0; row < row_count; ++row) {
            result[row * info.columns + column] = column_slice[row];
        }
    }
    return result;
}

template <class T>
std::vector<std::uint8_t> encode_interleaved(const std::vector<T>& values,
                                             std::size_t rows,
                                             std::size_t columns,
                                             Options options = {}) {
    if (values.size() != rows * columns) {
        throw SprintzError("sprintz: interleaved vector dimensions do not match");
    }
    return encode_interleaved<T>(values.data(), rows, columns, options);
}

template <class T>
std::vector<T> decode_interleaved(const std::vector<std::uint8_t>& packet) {
    return decode_interleaved<T>(packet.data(), packet.size());
}

}  // namespace sprintz

#endif
