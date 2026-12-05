#ifndef CBOR_CBOR_HPP
#define CBOR_CBOR_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cbor {

enum class ErrorCode {
    Truncated,
    InvalidHeader,
    ReservedAdditionalInfo,
    InvalidUtf8,
    DepthLimit,
    ItemLimit,
    SizeLimit,
    DuplicateKey,
    MapOrder,
    NonCanonical,
    UnexpectedBreak,
    InvalidIndefiniteChunk,
    TrailingData,
    InvalidType,
    InvalidArgument
};

class CborError : public std::runtime_error {
public:
    CborError(ErrorCode code, const std::string& message, std::size_t offset = 0);
    CborError(ErrorCode code, std::size_t offset, const char* message);

    ErrorCode code() const noexcept;
    std::size_t offset() const noexcept;

private:
    ErrorCode code_;
    std::size_t offset_;
};

struct Limits {
    std::size_t max_depth = 128;
    std::size_t max_items = 1'000'000;
    std::size_t max_string_bytes = 64ULL * 1024ULL * 1024ULL;
    std::size_t max_object_bytes = 64ULL * 1024ULL * 1024ULL;
};

struct DecodeOptions {
    Limits limits{};
    bool strict_deterministic = false;
};

struct EncodeOptions {
    bool shorten_floats = true;
};

using Bytes = std::vector<std::uint8_t>;
class Value;
using Array = std::vector<Value>;
struct MapEntry;
using Map = std::vector<MapEntry>;
struct TagValue;

struct FloatValue {
    double value = 0.0;
    int precision = 64;
    std::uint64_t bits = 0;
};

enum class ValueType : std::uint8_t {
    Null,
    Undefined,
    Boolean,
    Unsigned,
    Negative,
    Bytes,
    Text,
    Array,
    Map,
    Tag,
    Float,
    Simple
};

class Value {
public:
    Value() noexcept;
    Value(const Value& other);
    Value(Value&& other) noexcept;
    Value& operator=(const Value& other);
    Value& operator=(Value&& other) noexcept;
    ~Value();

    static Value null() noexcept;
    static Value undefined() noexcept;
    static Value boolean(bool value) noexcept;
    static Value unsigned_integer(std::uint64_t value) noexcept;
    static Value negative_integer(std::uint64_t argument) noexcept;
    static Value signed_integer(std::int64_t value) noexcept;
    static Value bytes(Bytes data) noexcept;
    static Value bytes(const std::uint8_t* data, std::size_t size);
    static Value text(std::string value);
    static Value text(const char* value);
    static Value array(Array items) noexcept;
    static Value map(Map entries) noexcept;
    static Value tag(std::uint64_t number, Value content) noexcept;
    static Value simple(std::uint8_t code) noexcept;
    static Value float16_bits(std::uint16_t bits) noexcept;
    static Value float16(double value) noexcept;
    static Value float32(float value) noexcept;
    static Value float32_bits(std::uint32_t bits) noexcept;
    static Value float64(double value) noexcept;

    ValueType type() const noexcept;
    bool is_null() const noexcept;
    bool is_undefined() const noexcept;
    bool is_boolean() const noexcept;
    bool is_unsigned() const noexcept;
    bool is_negative() const noexcept;
    bool is_bytes() const noexcept;
    bool is_text() const noexcept;
    bool is_array() const noexcept;
    bool is_map() const noexcept;
    bool is_tag() const noexcept;
    bool is_float() const noexcept;
    bool is_simple() const noexcept;

    bool boolean() const;
    std::uint64_t unsigned_integer() const;
    std::uint64_t negative_argument() const;
    std::optional<std::int64_t> signed_integer() const;
    const Bytes& bytes() const;
    const std::string& text() const;
    const Array& array() const;
    const Map& map() const;
    const TagValue& tag() const;
    const FloatValue& floating() const;
    std::uint8_t simple_code() const;

    bool operator==(const Value& other) const;
    bool operator!=(const Value& other) const;

private:
    ValueType type_ = ValueType::Null;
    bool boolean_value_ = false;
    std::uint64_t uint_value_ = 0;
    Bytes bytes_value_;
    std::string text_value_;
    Array array_value_;
    Map map_value_;
    std::shared_ptr<TagValue> tag_value_;
    FloatValue float_value_;
    std::uint8_t simple_value_ = 0;
};

struct MapEntry {
    Value key;
    Value value;

    bool operator==(const MapEntry& other) const {
        return key == other.key && value == other.value;
    }
};

struct TagValue {
    std::uint64_t number = 0;
    Value content;
};

bool valid_utf8(const std::string& text) noexcept;
bool valid_utf8(const std::uint8_t* data, std::size_t size) noexcept;

std::uint16_t double_to_half_bits(double value) noexcept;
std::uint16_t float_to_half_bits(float value) noexcept;
float half_to_float(std::uint16_t bits) noexcept;
double half_to_double(std::uint16_t bits) noexcept;
std::uint32_t double_to_float_bits(double value) noexcept;
double float_bits_to_double(std::uint32_t bits) noexcept;
std::uint64_t double_to_bits(double value) noexcept;
double bits_to_double(std::uint64_t bits) noexcept;

std::vector<std::uint8_t> encode(const Value& value, const EncodeOptions& options = {});
std::vector<std::uint8_t> encode_deterministic(const Value& value);

struct DecodedValue {
    Value value;
    std::size_t consumed = 0;
};

DecodedValue decode_one(const std::uint8_t* data, std::size_t size,
                        const DecodeOptions& options = {});
Value decode(const std::uint8_t* data, std::size_t size,
             const DecodeOptions& options = {});
Value decode(const std::vector<std::uint8_t>& data,
             const DecodeOptions& options = {});
Value decode_deterministic(const std::uint8_t* data, std::size_t size,
                           const Limits& limits = {});
Value decode_deterministic(const std::vector<std::uint8_t>& data,
                           const Limits& limits = {});
void validate_deterministic(const std::uint8_t* data, std::size_t size,
                           const Limits& limits = {});
void validate_deterministic(const std::vector<std::uint8_t>& data,
                           const Limits& limits = {});
bool is_deterministic(const std::uint8_t* data, std::size_t size,
                      const Limits& limits = {});
bool is_deterministic(const std::vector<std::uint8_t>& data,
                      const Limits& limits = {});

class StreamDecoder {
public:
    explicit StreamDecoder(Limits limits = {}, bool strict_deterministic = false);

    void feed(const std::uint8_t* data, std::size_t size);
    void feed(const std::vector<std::uint8_t>& chunk);
    void feed(std::string_view chunk);

    bool try_decode(Value& value);
    void finish();
    std::size_t buffered_size() const noexcept;

private:
    Limits limits_;
    bool strict_deterministic_;
    std::vector<std::uint8_t> buffer_;
};

Value decode_fragments(const std::vector<std::vector<std::uint8_t>>& fragments,
                       const Limits& limits = {},
                       bool strict_deterministic = false);

std::string hex_encode(const std::uint8_t* data, std::size_t size);
std::string hex_encode(const std::vector<std::uint8_t>& data);
Bytes hex_decode(std::string_view hex);

} // namespace cbor

#endif
