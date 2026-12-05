#include "cbor/cbor.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>

namespace cbor {

CborError::CborError(ErrorCode code, const std::string& message, std::size_t offset)
    : std::runtime_error(message), code_(code), offset_(offset) {}

CborError::CborError(ErrorCode code, std::size_t offset, const char* message)
    : CborError(code, std::string(message), offset) {}

ErrorCode CborError::code() const noexcept {
    return code_;
}

std::size_t CborError::offset() const noexcept {
    return offset_;
}

namespace {

[[noreturn]] void fail(ErrorCode code, std::size_t offset, const char* message) {
    throw CborError(code, message, offset);
}

bool is_continuation(std::uint8_t byte) noexcept {
    return (byte & 0xC0U) == 0x80U;
}

} // namespace

bool valid_utf8(const std::uint8_t* data, std::size_t size) noexcept {
    if (data == nullptr) {
        return size == 0;
    }

    std::size_t index = 0;
    while (index < size) {
        const std::uint8_t lead = data[index];
        if (lead < 0x80U) {
            ++index;
            continue;
        }
        if (lead < 0xC2U || lead > 0xF4U) {
            return false;
        }

        const std::size_t extra = lead < 0xE0U ? 1U : (lead < 0xF0U ? 2U : 3U);
        if (index + extra >= size) {
            return false;
        }

        if (lead == 0xE0U && (data[index + 1U] < 0xA0U || data[index + 1U] > 0xBFU)) {
            return false;
        }
        if (lead == 0xEDU && (data[index + 1U] < 0x80U || data[index + 1U] > 0x9FU)) {
            return false;
        }
        if (lead == 0xF0U && (data[index + 1U] < 0x90U || data[index + 1U] > 0xBFU)) {
            return false;
        }
        if (lead == 0xF4U && (data[index + 1U] < 0x80U || data[index + 1U] > 0x8FU)) {
            return false;
        }

        for (std::size_t offset = 1; offset <= extra; ++offset) {
            if (!is_continuation(data[index + offset])) {
                return false;
            }
        }
        index += extra + 1U;
    }
    return true;
}

bool valid_utf8(const std::string& text) noexcept {
    return valid_utf8(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
}

std::uint64_t double_to_bits(double value) noexcept {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

double bits_to_double(std::uint64_t bits) noexcept {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::uint32_t double_to_float_bits(double value) noexcept {
    float narrowed = static_cast<float>(value);
    std::uint32_t bits = 0;
    std::memcpy(&bits, &narrowed, sizeof(bits));
    return bits;
}

double float_bits_to_double(std::uint32_t bits) noexcept {
    float value = 0.0F;
    std::memcpy(&value, &bits, sizeof(value));
    return static_cast<double>(value);
}

float half_to_float(std::uint16_t bits) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(bits >> 15) & 1U;
    const std::uint32_t exponent = static_cast<std::uint32_t>((bits >> 10) & 0x1FU);
    const std::uint32_t fraction = static_cast<std::uint32_t>(bits & 0x03FFU);

    std::uint32_t float_bits = 0;
    if (exponent == 0U) {
        if (fraction == 0U) {
            float_bits = sign << 31;
        } else {
            std::uint32_t mantissa = fraction;
            int shifts = 0;
            while ((mantissa & 0x0400U) == 0U) {
                mantissa <<= 1;
                ++shifts;
            }
            const int unbiased_exponent = -14 - shifts;
            const std::uint32_t float_exponent =
                static_cast<std::uint32_t>(unbiased_exponent + 127);
            const std::uint32_t float_fraction = (mantissa & 0x03FFU) << 13;
            float_bits = (sign << 31) | (float_exponent << 23) | float_fraction;
        }
    } else if (exponent == 0x1FU) {
        float_bits = (sign << 31) | 0x7F800000U | (fraction << 13);
    } else {
        const std::uint32_t float_exponent = exponent + 112U;
        float_bits = (sign << 31) | (float_exponent << 23) | (fraction << 13);
    }

    float value = 0.0F;
    std::memcpy(&value, &float_bits, sizeof(value));
    return value;
}

double half_to_double(std::uint16_t bits) noexcept {
    return static_cast<double>(half_to_float(bits));
}

std::uint16_t float_to_half_bits(float value) noexcept {
    return double_to_half_bits(static_cast<double>(value));
}

std::uint16_t double_to_half_bits(double value) noexcept {
    const std::uint64_t bits = double_to_bits(value);
    const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 63) & 1ULL);
    const std::uint32_t exponent =
        static_cast<std::uint32_t>((bits >> 52) & 0x7FFULL);
    const std::uint64_t fraction = bits & ((1ULL << 52) - 1ULL);
    const std::uint16_t sign_bits = static_cast<std::uint16_t>(sign << 15);

    if (exponent == 0x7FFU) {
        if (fraction == 0U) {
            return static_cast<std::uint16_t>(sign_bits | 0x7C00U);
        }
        std::uint16_t half_fraction =
            static_cast<std::uint16_t>(fraction >> 42);
        if (half_fraction == 0U) {
            half_fraction = 0x0001U;
        }
        return static_cast<std::uint16_t>(sign_bits | 0x7C00U | half_fraction);
    }

    if (exponent == 0U) {
        return sign_bits;
    }

    const int unbiased_exponent = static_cast<int>(exponent) - 1023;
    const std::uint64_t significand = (1ULL << 52) | fraction;

    if (unbiased_exponent > 15) {
        return static_cast<std::uint16_t>(sign_bits | 0x7C00U);
    }

    if (unbiased_exponent >= -14) {
        constexpr int retained_shift = 42;
        const std::uint64_t raw = significand >> retained_shift;
        const std::uint64_t round_bit = (significand >> (retained_shift - 1)) & 1ULL;
        const std::uint64_t sticky =
            significand & ((1ULL << (retained_shift - 1)) - 1ULL);
        const bool round_up =
            round_bit != 0U && (sticky != 0U || (raw & 1ULL) != 0U);
        std::uint64_t rounded = raw + (round_up ? 1U : 0U);
        int half_exponent = unbiased_exponent + 15;

        if (rounded == 2048U) {
            rounded = 1024U;
            ++half_exponent;
        }
        if (half_exponent >= 31) {
            return static_cast<std::uint16_t>(sign_bits | 0x7C00U);
        }

        const std::uint16_t half_fraction =
            static_cast<std::uint16_t>(rounded - 1024U);
        return static_cast<std::uint16_t>(
            sign_bits | static_cast<std::uint16_t>(half_exponent << 10) | half_fraction);
    }

    if (unbiased_exponent < -25) {
        return sign_bits;
    }

    const int shift = 28 - unbiased_exponent;
    const std::uint64_t raw = significand >> shift;
    const std::uint64_t round_bit = (significand >> (shift - 1)) & 1ULL;
    const std::uint64_t sticky = significand & ((1ULL << (shift - 1)) - 1ULL);
    const bool round_up =
        round_bit != 0U && (sticky != 0U || (raw & 1ULL) != 0U);
    const std::uint64_t half_fraction = raw + (round_up ? 1U : 0U);

    if (half_fraction == 0U) {
        return sign_bits;
    }
    if (half_fraction == 1024U) {
        return static_cast<std::uint16_t>(sign_bits | 0x0400U);
    }
    return static_cast<std::uint16_t>(sign_bits | half_fraction);
}

std::string hex_encode(const std::uint8_t* data, std::size_t size) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.resize(size * 2U);
    for (std::size_t index = 0; index < size; ++index) {
        result[index * 2U] = digits[(data[index] >> 4) & 0x0FU];
        result[index * 2U + 1U] = digits[data[index] & 0x0FU];
    }
    return result;
}

std::string hex_encode(const std::vector<std::uint8_t>& data) {
    return hex_encode(data.data(), data.size());
}

namespace {

int hex_nibble(char character) noexcept {
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    return -1;
}

} // namespace

Bytes hex_decode(std::string_view hex) {
    if (hex.size() % 2U != 0U) {
        throw CborError(ErrorCode::InvalidArgument, "hexadecimal CBOR test vector has odd length");
    }
    Bytes result;
    result.reserve(hex.size() / 2U);
    for (std::size_t index = 0; index < hex.size(); index += 2U) {
        const int high = hex_nibble(hex[index]);
        const int low = hex_nibble(hex[index + 1U]);
        if (high < 0 || low < 0) {
            throw CborError(ErrorCode::InvalidArgument, "hexadecimal CBOR test vector contains invalid digit");
        }
        result.push_back(static_cast<std::uint8_t>((high << 4) | low));
    }
    return result;
}

Value::Value() noexcept = default;
Value::Value(const Value&) = default;
Value::Value(Value&&) noexcept = default;
Value& Value::operator=(const Value&) = default;
Value& Value::operator=(Value&&) noexcept = default;
Value::~Value() = default;

Value Value::null() noexcept {
    return Value{};
}

Value Value::undefined() noexcept {
    Value result;
    result.type_ = ValueType::Undefined;
    return result;
}

Value Value::boolean(bool value) noexcept {
    Value result;
    result.type_ = ValueType::Boolean;
    result.boolean_value_ = value;
    return result;
}

Value Value::unsigned_integer(std::uint64_t value) noexcept {
    Value result;
    result.type_ = ValueType::Unsigned;
    result.uint_value_ = value;
    return result;
}

Value Value::negative_integer(std::uint64_t argument) noexcept {
    Value result;
    result.type_ = ValueType::Negative;
    result.uint_value_ = argument;
    return result;
}

Value Value::signed_integer(std::int64_t value) noexcept {
    if (value >= 0) {
        return unsigned_integer(static_cast<std::uint64_t>(value));
    }
    return negative_integer(static_cast<std::uint64_t>(-(value + 1)));
}

Value Value::bytes(Bytes data) noexcept {
    Value result;
    result.type_ = ValueType::Bytes;
    result.bytes_value_ = std::move(data);
    return result;
}

Value Value::bytes(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return bytes(Bytes{});
    }
    if (data == nullptr) {
        throw CborError(ErrorCode::InvalidArgument, "null byte buffer with non-zero size");
    }
    return bytes(Bytes(data, data + size));
}

Value Value::text(std::string value) {
    if (!valid_utf8(value)) {
        throw CborError(ErrorCode::InvalidUtf8, "text string is not valid UTF-8");
    }
    Value result;
    result.type_ = ValueType::Text;
    result.text_value_ = std::move(value);
    return result;
}

Value Value::text(const char* value) {
    if (value == nullptr) {
        throw CborError(ErrorCode::InvalidArgument, "null text string");
    }
    return text(std::string(value));
}

Value Value::array(Array items) noexcept {
    Value result;
    result.type_ = ValueType::Array;
    result.array_value_ = std::move(items);
    return result;
}

Value Value::map(Map entries) noexcept {
    Value result;
    result.type_ = ValueType::Map;
    result.map_value_ = std::move(entries);
    return result;
}

Value Value::tag(std::uint64_t number, Value content) noexcept {
    Value result;
    result.type_ = ValueType::Tag;
    result.tag_value_ = std::make_shared<TagValue>();
    result.tag_value_->number = number;
    result.tag_value_->content = std::move(content);
    return result;
}

Value Value::simple(std::uint8_t code) noexcept {
    Value result;
    result.type_ = ValueType::Simple;
    result.simple_value_ = code;
    return result;
}

Value Value::float16_bits(std::uint16_t bits) noexcept {
    Value result;
    result.type_ = ValueType::Float;
    result.float_value_.precision = 16;
    result.float_value_.bits = bits;
    result.float_value_.value = half_to_double(bits);
    return result;
}

Value Value::float16(double value) noexcept {
    return float16_bits(double_to_half_bits(value));
}

Value Value::float32(float value) noexcept {
    Value result;
    result.type_ = ValueType::Float;
    result.float_value_.precision = 32;
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    result.float_value_.bits = bits;
    result.float_value_.value = static_cast<double>(value);
    return result;
}

Value Value::float32_bits(std::uint32_t bits) noexcept {
    float value = 0.0F;
    std::memcpy(&value, &bits, sizeof(value));
    return Value::float32(value);
}

Value Value::float64(double value) noexcept {
    Value result;
    result.type_ = ValueType::Float;
    result.float_value_.precision = 64;
    result.float_value_.bits = double_to_bits(value);
    result.float_value_.value = value;
    return result;
}

ValueType Value::type() const noexcept {
    return type_;
}

bool Value::is_null() const noexcept { return type_ == ValueType::Null; }
bool Value::is_undefined() const noexcept { return type_ == ValueType::Undefined; }
bool Value::is_boolean() const noexcept { return type_ == ValueType::Boolean; }
bool Value::is_unsigned() const noexcept { return type_ == ValueType::Unsigned; }
bool Value::is_negative() const noexcept { return type_ == ValueType::Negative; }
bool Value::is_bytes() const noexcept { return type_ == ValueType::Bytes; }
bool Value::is_text() const noexcept { return type_ == ValueType::Text; }
bool Value::is_array() const noexcept { return type_ == ValueType::Array; }
bool Value::is_map() const noexcept { return type_ == ValueType::Map; }
bool Value::is_tag() const noexcept { return type_ == ValueType::Tag; }
bool Value::is_float() const noexcept { return type_ == ValueType::Float; }
bool Value::is_simple() const noexcept { return type_ == ValueType::Simple; }

bool Value::boolean() const {
    if (!is_boolean()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not a boolean");
    }
    return boolean_value_;
}

std::uint64_t Value::unsigned_integer() const {
    if (!is_unsigned()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not an unsigned integer");
    }
    return uint_value_;
}

std::uint64_t Value::negative_argument() const {
    if (!is_negative()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not a negative integer");
    }
    return uint_value_;
}

std::optional<std::int64_t> Value::signed_integer() const {
    if (is_unsigned()) {
        if (uint_value_ <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return static_cast<std::int64_t>(uint_value_);
        }
        return std::nullopt;
    }
    if (is_negative()) {
        const std::uint64_t max_signed_argument =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (uint_value_ > max_signed_argument) {
            return std::nullopt;
        }
        const std::int64_t argument = static_cast<std::int64_t>(uint_value_);
        return -argument - 1;
    }
    return std::nullopt;
}

const Bytes& Value::bytes() const {
    if (!is_bytes()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not a byte string");
    }
    return bytes_value_;
}

const std::string& Value::text() const {
    if (!is_text()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not a text string");
    }
    return text_value_;
}

const Array& Value::array() const {
    if (!is_array()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not an array");
    }
    return array_value_;
}

const Map& Value::map() const {
    if (!is_map()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not a map");
    }
    return map_value_;
}

const TagValue& Value::tag() const {
    if (!is_tag() || !tag_value_) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not a tag");
    }
    return *tag_value_;
}

const FloatValue& Value::floating() const {
    if (!is_float()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not a floating-point number");
    }
    return float_value_;
}

std::uint8_t Value::simple_code() const {
    if (!is_simple()) {
        throw CborError(ErrorCode::InvalidType, "CBOR value is not a simple value");
    }
    return simple_value_;
}

bool Value::operator==(const Value& other) const {
    if (type_ != other.type_) {
        return false;
    }
    switch (type_) {
    case ValueType::Null:
    case ValueType::Undefined:
        return true;
    case ValueType::Boolean:
        return boolean_value_ == other.boolean_value_;
    case ValueType::Unsigned:
    case ValueType::Negative:
    case ValueType::Simple:
        return uint_value_ == other.uint_value_ && simple_value_ == other.simple_value_;
    case ValueType::Bytes:
        return bytes_value_ == other.bytes_value_;
    case ValueType::Text:
        return text_value_ == other.text_value_;
    case ValueType::Array:
        return array_value_ == other.array_value_;
    case ValueType::Map:
        return map_value_ == other.map_value_;
    case ValueType::Tag:
        return tag_value_ && other.tag_value_ &&
               tag_value_->number == other.tag_value_->number &&
               tag_value_->content == other.tag_value_->content;
    case ValueType::Float:
        return float_value_.value == other.float_value_.value;
    }
    return false;
}

bool Value::operator!=(const Value& other) const {
    return !(*this == other);
}

namespace {

class Encoder {
public:
    explicit Encoder(EncodeOptions options) : options_(options) {}

    std::vector<std::uint8_t> take() {
        return std::move(output_);
    }

    void encode_value(const Value& value) {
        switch (value.type()) {
        case ValueType::Null:
            push(0xF6U);
            break;
        case ValueType::Undefined:
            push(0xF7U);
            break;
        case ValueType::Boolean:
            push(value.boolean() ? 0xF5U : 0xF4U);
            break;
        case ValueType::Simple:
            write_head(7U, value.simple_code());
            break;
        case ValueType::Unsigned:
            write_head(0U, value.unsigned_integer());
            break;
        case ValueType::Negative:
            write_head(1U, value.negative_argument());
            break;
        case ValueType::Bytes:
            write_head(2U, static_cast<std::uint64_t>(value.bytes().size()));
            append(value.bytes().data(), value.bytes().size());
            break;
        case ValueType::Text: {
            const std::string& text = value.text();
            if (!valid_utf8(text)) {
                throw CborError(ErrorCode::InvalidUtf8, "cannot encode invalid UTF-8 text");
            }
            write_head(3U, static_cast<std::uint64_t>(text.size()));
            append(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
            break;
        }
        case ValueType::Array:
            write_head(4U, static_cast<std::uint64_t>(value.array().size()));
            for (const Value& item : value.array()) {
                encode_value(item);
            }
            break;
        case ValueType::Map:
            encode_map(value.map());
            break;
        case ValueType::Tag:
            write_head(6U, value.tag().number);
            encode_value(value.tag().content);
            break;
        case ValueType::Float:
            encode_float(value.floating());
            break;
        }
    }

private:
    struct SortedEntry {
        Bytes key_bytes;
        const MapEntry* entry;
    };

    void push(std::uint8_t byte) {
        output_.push_back(byte);
    }

    void append(const std::uint8_t* data, std::size_t size) {
        if (size != 0) {
            output_.insert(output_.end(), data, data + size);
        }
    }

    void write_be(std::uint64_t value, int bytes) {
        for (int index = bytes - 1; index >= 0; --index) {
            const int shift = index * 8;
            push(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
        }
    }

    void write_head(std::uint8_t major, std::uint64_t argument) {
        const std::uint8_t prefix = static_cast<std::uint8_t>(major << 5);
        if (argument <= 23U) {
            push(static_cast<std::uint8_t>(prefix | static_cast<std::uint8_t>(argument)));
        } else if (argument <= 0xFFU) {
            push(static_cast<std::uint8_t>(prefix | 24U));
            push(static_cast<std::uint8_t>(argument));
        } else if (argument <= 0xFFFFU) {
            push(static_cast<std::uint8_t>(prefix | 25U));
            write_be(argument, 2);
        } else if (argument <= 0xFFFFFFFFULL) {
            push(static_cast<std::uint8_t>(prefix | 26U));
            write_be(argument, 4);
        } else {
            push(static_cast<std::uint8_t>(prefix | 27U));
            write_be(argument, 8);
        }
    }

    void write_float16(std::uint16_t bits) {
        push(0xF9U);
        write_be(bits, 2);
    }

    void write_float32(std::uint32_t bits) {
        push(0xFAU);
        write_be(bits, 4);
    }

    void write_float64(std::uint64_t bits) {
        push(0xFBU);
        write_be(bits, 8);
    }

    void encode_float(const FloatValue& floating) {
        if (options_.shorten_floats) {
            const double value = floating.value;
            if (std::isfinite(value)) {
                const std::uint16_t half_bits = double_to_half_bits(value);
                if (half_to_double(half_bits) == value) {
                    write_float16(half_bits);
                    return;
                }
                const std::uint32_t single_bits = double_to_float_bits(value);
                if (float_bits_to_double(single_bits) == value) {
                    write_float32(single_bits);
                    return;
                }
                write_float64(double_to_bits(value));
                return;
            }
            write_float16(double_to_half_bits(value));
            return;
        }

        if (floating.precision == 16) {
            write_float16(static_cast<std::uint16_t>(floating.bits));
        } else if (floating.precision == 32) {
            write_float32(static_cast<std::uint32_t>(floating.bits));
        } else {
            write_float64(floating.bits);
        }
    }

    void encode_map(const Map& map) {
        std::vector<SortedEntry> sorted;
        sorted.reserve(map.size());
        for (const MapEntry& entry : map) {
            Encoder key_encoder(options_);
            key_encoder.encode_value(entry.key);
            sorted.push_back(SortedEntry{key_encoder.take(), &entry});
        }

        std::sort(sorted.begin(), sorted.end(),
                  [](const SortedEntry& left, const SortedEntry& right) {
                      return left.key_bytes < right.key_bytes;
                  });

        for (std::size_t index = 1; index < sorted.size(); ++index) {
            if (sorted[index].key_bytes == sorted[index - 1].key_bytes) {
                throw CborError(ErrorCode::DuplicateKey,
                                "deterministic CBOR map contains duplicate encoded keys");
            }
        }

        write_head(5U, static_cast<std::uint64_t>(sorted.size()));
        for (const SortedEntry& entry : sorted) {
            append(entry.key_bytes.data(), entry.key_bytes.size());
            encode_value(entry.entry->value);
        }
    }

    EncodeOptions options_;
    std::vector<std::uint8_t> output_;
};

class DepthGuard {
public:
    DepthGuard(std::size_t& depth, std::size_t limit) : depth_(depth) {
        if (depth_ >= limit) {
            throw CborError(ErrorCode::DepthLimit, "CBOR nesting depth limit exceeded");
        }
        ++depth_;
    }

    ~DepthGuard() {
        --depth_;
    }

    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;

private:
    std::size_t& depth_;
};

struct Header {
    std::uint8_t major = 0;
    std::uint8_t additional = 0;
    std::uint64_t argument = 0;
    std::size_t start = 0;
    bool indefinite = false;
};

class Parser {
public:
    Parser(const std::uint8_t* data, std::size_t size, DecodeOptions options)
        : data_(data), size_(size), options_(std::move(options)) {}

    DecodedValue parse_one() {
        Value value = parse_value();
        return DecodedValue{std::move(value), position_};
    }

    Value parse_document() {
        Value value = parse_value();
        if (position_ != size_) {
            fail(ErrorCode::TrailingData, position_, "trailing bytes after CBOR document");
        }
        return value;
    }

private:
    std::uint8_t read_byte() {
        if (position_ >= size_) {
            fail(ErrorCode::Truncated, size_, "unexpected end of CBOR input");
        }
        return data_[position_++];
    }

    std::uint8_t peek_byte() {
        if (position_ >= size_) {
            fail(ErrorCode::Truncated, size_, "unexpected end of CBOR input");
        }
        return data_[position_];
    }

    std::uint64_t read_be(int bytes) {
        std::uint64_t value = 0;
        for (int index = 0; index < bytes; ++index) {
            value = (value << 8) | read_byte();
        }
        return value;
    }

    Bytes read_bytes(std::uint64_t length) {
        const std::uint64_t remaining = static_cast<std::uint64_t>(size_ - position_);
        if (length > remaining) {
            fail(ErrorCode::Truncated, position_, "CBOR string payload extends past end of input");
        }
        Bytes result(static_cast<std::size_t>(length));
        if (length != 0) {
            std::memcpy(result.data(), data_ + position_, static_cast<std::size_t>(length));
            position_ += static_cast<std::size_t>(length);
        }
        return result;
    }

    Header read_header() {
        Header header;
        header.start = position_;
        const std::uint8_t initial = read_byte();
        header.major = static_cast<std::uint8_t>(initial >> 5);
        header.additional = static_cast<std::uint8_t>(initial & 0x1FU);

        if (header.additional == 31U) {
            header.indefinite = true;
            return header;
        }
        if (header.additional < 24U) {
            header.argument = header.additional;
            return header;
        }
        if (header.additional == 24U) {
            header.argument = read_byte();
            if (options_.strict_deterministic && header.argument < 24U) {
                fail(ErrorCode::NonCanonical, header.start,
                     "integer or length uses a non-shortest additional-information form");
            }
            return header;
        }
        if (header.additional == 25U) {
            if (header.major == 7U) {
                return header;
            }
            header.argument = read_be(2);
            if (options_.strict_deterministic && header.argument < 0x100U) {
                fail(ErrorCode::NonCanonical, header.start,
                     "integer or length uses a non-shortest uint16 form");
            }
            return header;
        }
        if (header.additional == 26U) {
            if (header.major == 7U) {
                return header;
            }
            header.argument = read_be(4);
            if (options_.strict_deterministic && header.argument < 0x10000ULL) {
                fail(ErrorCode::NonCanonical, header.start,
                     "integer or length uses a non-shortest uint32 form");
            }
            return header;
        }
        if (header.additional == 27U) {
            if (header.major == 7U) {
                return header;
            }
            header.argument = read_be(8);
            if (options_.strict_deterministic && header.argument < 0x100000000ULL) {
                fail(ErrorCode::NonCanonical, header.start,
                     "integer or length uses a non-shortest uint64 form");
            }
            return header;
        }
        fail(ErrorCode::ReservedAdditionalInfo, header.start,
             "CBOR additional information values 28..30 are reserved");
    }

    Value parse_value() {
        DepthGuard guard(depth_, options_.limits.max_depth);
        Header header = read_header();

        if (options_.strict_deterministic && header.indefinite) {
            fail(ErrorCode::NonCanonical, header.start,
                 "deterministic CBOR forbids indefinite-length encoding");
        }

        switch (header.major) {
        case 0:
            return Value::unsigned_integer(header.argument);
        case 1:
            return Value::negative_integer(header.argument);
        case 2:
            return parse_byte_string(header);
        case 3:
            return parse_text_string(header);
        case 4:
            return parse_array(header);
        case 5:
            return parse_map(header);
        case 6: {
            Value content = parse_value();
            return Value::tag(header.argument, std::move(content));
        }
        case 7:
            return parse_simple_or_float(header);
        }
        fail(ErrorCode::InvalidHeader, header.start, "unknown CBOR major type");
    }

    Value parse_byte_string(const Header& header) {
        if (!header.indefinite) {
            if (header.argument > options_.limits.max_string_bytes) {
                fail(ErrorCode::SizeLimit, header.start, "CBOR byte string exceeds configured memory limit");
            }
            return Value::bytes(read_bytes(header.argument));
        }

        Bytes reassembled;
        std::size_t chunk_count = 0;
        while (true) {
            const std::uint8_t marker = peek_byte();
            if (marker == 0xFFU) {
                ++position_;
                break;
            }

            const Header chunk = read_header();
            if (chunk.major != 2U) {
                fail(ErrorCode::InvalidIndefiniteChunk, chunk.start,
                     "indefinite byte string contains a non-byte-string chunk");
            }
            if (chunk.indefinite) {
                fail(ErrorCode::InvalidIndefiniteChunk, chunk.start,
                     "indefinite byte string contains a nested indefinite chunk");
            }
            if (chunk.argument > options_.limits.max_string_bytes) {
                fail(ErrorCode::SizeLimit, chunk.start, "CBOR byte-string chunk exceeds memory limit");
            }

            Bytes part = read_bytes(chunk.argument);
            if (chunk_count >= options_.limits.max_items) {
                fail(ErrorCode::ItemLimit, chunk.start, "too many indefinite string chunks");
            }
            if (reassembled.size() > options_.limits.max_string_bytes - part.size()) {
                fail(ErrorCode::SizeLimit, chunk.start,
                     "reassembled CBOR byte string exceeds configured memory limit");
            }
            reassembled.insert(reassembled.end(), part.begin(), part.end());
            ++chunk_count;
        }
        return Value::bytes(std::move(reassembled));
    }

    Value parse_text_string(const Header& header) {
        if (!header.indefinite) {
            if (header.argument > options_.limits.max_string_bytes) {
                fail(ErrorCode::SizeLimit, header.start, "CBOR text string exceeds configured memory limit");
            }
            Bytes raw = read_bytes(header.argument);
            if (!valid_utf8(raw.data(), raw.size())) {
                fail(ErrorCode::InvalidUtf8, header.start, "CBOR text string contains invalid UTF-8");
            }
            std::string text(reinterpret_cast<const char*>(raw.data()), raw.size());
            return Value::text(std::move(text));
        }

        Bytes reassembled;
        std::size_t chunk_count = 0;
        while (true) {
            const std::uint8_t marker = peek_byte();
            if (marker == 0xFFU) {
                ++position_;
                break;
            }

            const Header chunk = read_header();
            if (chunk.major != 3U) {
                fail(ErrorCode::InvalidIndefiniteChunk, chunk.start,
                     "indefinite text string contains a non-text-string chunk");
            }
            if (chunk.indefinite) {
                fail(ErrorCode::InvalidIndefiniteChunk, chunk.start,
                     "indefinite text string contains a nested indefinite chunk");
            }
            if (chunk.argument > options_.limits.max_string_bytes) {
                fail(ErrorCode::SizeLimit, chunk.start, "CBOR text-string chunk exceeds memory limit");
            }

            Bytes part = read_bytes(chunk.argument);
            if (!valid_utf8(part.data(), part.size())) {
                fail(ErrorCode::InvalidUtf8, chunk.start, "CBOR text chunk contains invalid UTF-8");
            }
            if (chunk_count >= options_.limits.max_items) {
                fail(ErrorCode::ItemLimit, chunk.start, "too many indefinite text chunks");
            }
            if (reassembled.size() > options_.limits.max_string_bytes - part.size()) {
                fail(ErrorCode::SizeLimit, chunk.start,
                     "reassembled CBOR text string exceeds configured memory limit");
            }
            reassembled.insert(reassembled.end(), part.begin(), part.end());
            ++chunk_count;
        }
        if (!valid_utf8(reassembled.data(), reassembled.size())) {
            fail(ErrorCode::InvalidUtf8, header.start, "reassembled CBOR text is not valid UTF-8");
        }
        std::string text(reinterpret_cast<const char*>(reassembled.data()), reassembled.size());
        return Value::text(std::move(text));
    }

    Value parse_array(const Header& header) {
        Array items;
        if (!header.indefinite) {
            if (header.argument > options_.limits.max_items) {
                fail(ErrorCode::ItemLimit, header.start, "CBOR array exceeds configured item limit");
            }
            items.reserve(static_cast<std::size_t>(header.argument));
            for (std::uint64_t index = 0; index < header.argument; ++index) {
                items.push_back(parse_value());
            }
        } else {
            while (true) {
                const std::uint8_t marker = peek_byte();
                if (marker == 0xFFU) {
                    ++position_;
                    break;
                }
                if (items.size() >= options_.limits.max_items) {
                    fail(ErrorCode::ItemLimit, header.start,
                         "indefinite CBOR array exceeds configured item limit");
                }
                items.push_back(parse_value());
            }
        }
        return Value::array(std::move(items));
    }

    MapEntry parse_map_entry(Bytes& previous_key, bool& has_previous_key) {
        const std::size_t key_start = position_;
        Value key = parse_value();
        const std::size_t key_end = position_;
        Bytes encoded_key(data_ + key_start, data_ + key_end);

        if (options_.strict_deterministic) {
            if (has_previous_key) {
                if (encoded_key == previous_key) {
                    fail(ErrorCode::DuplicateKey, key_start,
                         "deterministic CBOR map contains duplicate key");
                }
                if (encoded_key < previous_key) {
                    fail(ErrorCode::MapOrder, key_start,
                         "deterministic CBOR map keys are not in bytewise lexicographic order");
                }
            }
            previous_key = std::move(encoded_key);
            has_previous_key = true;
        }

        Value value = parse_value();
        return MapEntry{std::move(key), std::move(value)};
    }

    Value parse_map(const Header& header) {
        Map entries;
        Bytes previous_key;
        bool has_previous_key = false;

        if (!header.indefinite) {
            if (header.argument > options_.limits.max_items) {
                fail(ErrorCode::ItemLimit, header.start, "CBOR map exceeds configured entry limit");
            }
            entries.reserve(static_cast<std::size_t>(header.argument));
            for (std::uint64_t index = 0; index < header.argument; ++index) {
                entries.push_back(parse_map_entry(previous_key, has_previous_key));
            }
        } else {
            while (true) {
                const std::uint8_t marker = peek_byte();
                if (marker == 0xFFU) {
                    ++position_;
                    break;
                }
                if (entries.size() >= options_.limits.max_items) {
                    fail(ErrorCode::ItemLimit, header.start,
                         "indefinite CBOR map exceeds configured entry limit");
                }
                entries.push_back(parse_map_entry(previous_key, has_previous_key));
            }
        }
        return Value::map(std::move(entries));
    }

    Value parse_simple_or_float(const Header& header) {
        if (header.indefinite) {
            fail(ErrorCode::UnexpectedBreak, header.start, "unexpected CBOR break stop code");
        }
        if (header.additional <= 23U || header.additional == 24U) {
            const std::uint8_t code = header.additional == 24U
                                          ? static_cast<std::uint8_t>(header.argument)
                                          : static_cast<std::uint8_t>(header.additional);
            switch (code) {
            case 20U:
                return Value::boolean(false);
            case 21U:
                return Value::boolean(true);
            case 22U:
                return Value::null();
            case 23U:
                return Value::undefined();
            default:
                return Value::simple(code);
            }
        }
        if (header.additional == 25U) {
            const std::uint16_t bits = static_cast<std::uint16_t>(read_be(2));
            return Value::float16_bits(bits);
        }
        if (header.additional == 26U) {
            const std::uint32_t bits = static_cast<std::uint32_t>(read_be(4));
            return Value::float32_bits(bits);
        }
        const std::uint64_t bits = read_be(8);
        return Value::float64(bits_to_double(bits));
    }

    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t position_ = 0;
    DecodeOptions options_;
    std::size_t depth_ = 0;
};

} // namespace

std::vector<std::uint8_t> encode(const Value& value, const EncodeOptions& options) {
    Encoder encoder(options);
    encoder.encode_value(value);
    return encoder.take();
}

std::vector<std::uint8_t> encode_deterministic(const Value& value) {
    return encode(value, EncodeOptions{});
}

DecodedValue decode_one(const std::uint8_t* data, std::size_t size,
                         const DecodeOptions& options) {
    if (data == nullptr && size != 0) {
        throw CborError(ErrorCode::InvalidArgument, "null CBOR input buffer with non-zero size");
    }
    Parser parser(data, size, options);
    return parser.parse_one();
}

Value decode(const std::uint8_t* data, std::size_t size, const DecodeOptions& options) {
    if (data == nullptr && size != 0) {
        throw CborError(ErrorCode::InvalidArgument, "null CBOR input buffer with non-zero size");
    }
    if (size > options.limits.max_object_bytes) {
        throw CborError(ErrorCode::SizeLimit, 0,
                        "CBOR document exceeds configured single-object memory limit");
    }
    Parser parser(data, size, options);
    return parser.parse_document();
}

Value decode(const std::vector<std::uint8_t>& data, const DecodeOptions& options) {
    return decode(data.data(), data.size(), options);
}

Value decode_deterministic(const std::uint8_t* data, std::size_t size, const Limits& limits) {
    DecodeOptions options;
    options.limits = limits;
    options.strict_deterministic = true;
    Value value = decode(data, size, options);

    const Bytes canonical = encode(value);
    if (canonical.size() != size ||
        std::memcmp(canonical.data(), data, size) != 0) {
        std::size_t offset = 0;
        const std::size_t common = std::min(canonical.size(), size);
        while (offset < common && canonical[offset] == data[offset]) {
            ++offset;
        }
        throw CborError(ErrorCode::NonCanonical, offset,
                        "CBOR input is not in Core Deterministic Encoding");
    }
    return value;
}

Value decode_deterministic(const std::vector<std::uint8_t>& data, const Limits& limits) {
    return decode_deterministic(data.data(), data.size(), limits);
}

void validate_deterministic(const std::uint8_t* data, std::size_t size, const Limits& limits) {
    (void)decode_deterministic(data, size, limits);
}

void validate_deterministic(const std::vector<std::uint8_t>& data, const Limits& limits) {
    validate_deterministic(data.data(), data.size(), limits);
}

bool is_deterministic(const std::uint8_t* data, std::size_t size, const Limits& limits) {
    try {
        validate_deterministic(data, size, limits);
        return true;
    } catch (const CborError&) {
        return false;
    }
}

bool is_deterministic(const std::vector<std::uint8_t>& data, const Limits& limits) {
    return is_deterministic(data.data(), data.size(), limits);
}

StreamDecoder::StreamDecoder(Limits limits, bool strict_deterministic)
    : limits_(limits), strict_deterministic_(strict_deterministic) {}

void StreamDecoder::feed(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr && size != 0) {
        throw CborError(ErrorCode::InvalidArgument, "null stream chunk with non-zero size");
    }
    if (size > limits_.max_object_bytes ||
        buffer_.size() > limits_.max_object_bytes - size) {
        throw CborError(ErrorCode::SizeLimit, buffer_.size(),
                        "stream buffer exceeds configured single-object memory limit");
    }
    if (size != 0) {
        buffer_.insert(buffer_.end(), data, data + size);
    }
}

void StreamDecoder::feed(const std::vector<std::uint8_t>& chunk) {
    feed(chunk.data(), chunk.size());
}

void StreamDecoder::feed(std::string_view chunk) {
    feed(reinterpret_cast<const std::uint8_t*>(chunk.data()), chunk.size());
}

bool StreamDecoder::try_decode(Value& value) {
    DecodeOptions options;
    options.limits = limits_;
    options.strict_deterministic = strict_deterministic_;

    try {
        DecodedValue decoded = decode_one(buffer_.data(), buffer_.size(), options);
        value = std::move(decoded.value);
        buffer_.erase(buffer_.begin(),
                      buffer_.begin() + static_cast<std::ptrdiff_t>(decoded.consumed));
        return true;
    } catch (const CborError& error) {
        if (error.code() == ErrorCode::Truncated) {
            return false;
        }
        throw;
    }
}

void StreamDecoder::finish() {
    if (buffer_.empty()) {
        return;
    }
    throw CborError(ErrorCode::Truncated, buffer_.size(),
                    "stream ended with unconsumed CBOR bytes; call try_decode before finish");
}

std::size_t StreamDecoder::buffered_size() const noexcept {
    return buffer_.size();
}

Value decode_fragments(const std::vector<std::vector<std::uint8_t>>& fragments,
                       const Limits& limits, bool strict_deterministic) {
    StreamDecoder decoder(limits, strict_deterministic);
    for (const std::vector<std::uint8_t>& fragment : fragments) {
        decoder.feed(fragment);
    }
    Value result;
    if (!decoder.try_decode(result)) {
        throw CborError(ErrorCode::Truncated, 0,
                        "fragmented CBOR stream ended before a complete value");
    }
    decoder.finish();
    return result;
}

} // namespace cbor
