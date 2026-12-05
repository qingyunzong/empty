#ifndef AMQPLITE_TYPES_HPP
#define AMQPLITE_TYPES_HPP

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace amqplite {

// AMQP 0-9-1 error codes. Channel-class errors close the offending channel,
// connection-class errors tear down the whole connection.
enum class ErrorCode : uint16_t {
    kOk = 0,
    // Connection errors (class 5.1.x in the specification).
    kFrameEnd = 501,          // bad frame-end byte / malformed frame
    kFrameMax = 501,          // payload exceeds negotiated frame_max
    kIncomplete = 502,        // stream truncated / not enough data (internal)
    kFrameError = 502,        // syntactically incorrect frame
    kCommandInvalid = 503,    // frame not allowed in current channel state
    kChannelError = 504,      // channel-level failure
    kNotAllowed = 530,        // frame on channel 0 / illegal channel id
    kInternalError = 541,
    // Channel errors (class 5.4.x).
    kContentTooLarge = 311,
    kNoConsumers = 313,
    kNotFound = 404,
    kNoRoute = 404,
    kResourceLocked = 405,
    kPreconditionFailed = 406,
    kNotImplemented = 540,
};

enum class ErrorScope : uint8_t { kNone, kChannel, kConnection };

struct Error {
    ErrorCode code = ErrorCode::kOk;
    ErrorScope scope = ErrorScope::kNone;
    uint16_t channel = 0;
    std::string message;

    explicit operator bool() const { return code != ErrorCode::kOk; }
};

class FieldTable;
struct FieldArray;

using FieldTablePtr = std::shared_ptr<FieldTable>;

using FieldValue =
    std::variant<std::monostate, bool, int8_t, uint8_t, int16_t, uint16_t,
                 int32_t, uint32_t, int64_t, uint64_t, float, double,
                 std::string, FieldTablePtr, std::shared_ptr<FieldArray>>;

struct FieldArray {
    std::vector<FieldValue> items;
};

// Ordered map so wire encoding is deterministic and equality is structural.
class FieldTable {
public:
    using Container = std::map<std::string, FieldValue>;

    FieldTable() = default;

    bool contains(const std::string& key) const {
        return entries_.find(key) != entries_.end();
    }

    const FieldValue* find(const std::string& key) const {
        auto it = entries_.find(key);
        return it == entries_.end() ? nullptr : &it->second;
    }

    FieldValue* find(const std::string& key) {
        auto it = entries_.find(key);
        return it == entries_.end() ? nullptr : &it->second;
    }

    void set(const std::string& key, FieldValue value) {
        entries_[key] = std::move(value);
    }

    void erase(const std::string& key) { entries_.erase(key); }

    std::size_t size() const { return entries_.size(); }
    bool empty() const { return entries_.empty(); }
    Container::const_iterator begin() const { return entries_.begin(); }
    Container::const_iterator end() const { return entries_.end(); }

    static bool Equal(const FieldTable& a, const FieldTable& b);
    static bool EqualValue(const FieldValue& a, const FieldValue& b);

    FieldTablePtr clone() const;

private:
    Container entries_;
};

FieldTablePtr make_table();

// Structural equality over the variant (including nested tables/arrays).
bool field_equal(const FieldValue& a, const FieldValue& b);

}  // namespace amqplite

#endif  // AMQPLITE_TYPES_HPP
