#pragma once

#include "per/per_codec.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace per {

// ---------------------------------------------------------------------------
// Runtime schema model. Schemas are built at run time (no code generation and
// no ASN.1 parser required): a Schema describes either a SEQUENCE/struct
// (isChoice == false) or a CHOICE/union (isChoice == true).
//
// `fields` holds the root components (SEQUENCE) or root alternatives
// (CHOICE), in wire/canonical order. When `extensible` is true, `extensions`
// lists the extension additions (SEQUENCE slots) or extension alternatives
// (CHOICE), in version-append order.
// ---------------------------------------------------------------------------

enum class FieldType {
    Bool,         // ASN.1 BOOLEAN: one bit
    Integer,      // constrained INTEGER with [lower, upper]
    OctetString,  // unconstrained OCTET STRING: length determinant + octets
    Sequence,     // nested SEQUENCE, described by Field::nested
    Choice        // nested CHOICE, described by Field::nested
};

struct Schema;

struct Field {
    std::string name;
    FieldType type = FieldType::Integer;
    bool optional = false;  // SEQUENCE root/extension component is OPTIONAL

    // Constraints for FieldType::Integer (R = upper - lower + 1).
    int64_t lower = 0;
    int64_t upper = 0;

    // Nested schema for FieldType::Sequence / FieldType::Choice.
    std::shared_ptr<Schema> nested;
};

struct Schema {
    std::string name = "Message";
    bool isChoice = false;
    bool extensible = false;
    std::vector<Field> fields;
    std::vector<Field> extensions;
};

// ---------------------------------------------------------------------------
// Dynamic message value. A Value is a tagged variant; structured values own
// their children through shared pointers so recursive schemas are trivial.
// ---------------------------------------------------------------------------
class Value {
public:
    enum class Kind {
        Null,
        Bool,
        Integer,
        Octets,
        Struct,
        Choice,
        UnknownChoice  // An extension CHOICE alternative the local schema lacks.
    };

    static Value null() { return Value(Kind::Null); }
    static Value boolean(bool value) {
        Value result(Kind::Bool);
        result.bool_value_ = value;
        return result;
    }
    static Value integer(int64_t value) {
        Value result(Kind::Integer);
        result.int_value_ = value;
        return result;
    }
    static Value octets(std::vector<uint8_t> value) {
        Value result(Kind::Octets);
        result.octet_value_ = std::move(value);
        return result;
    }
    static Value structure() { return Value(Kind::Struct); }
    static Value choice(std::string alternative, Value value) {
        Value result(Kind::Choice);
        result.alternative_ = std::move(alternative);
        result.choice_value_ = std::make_shared<Value>(std::move(value));
        return result;
    }
    static Value unknownChoice(uint64_t ordinal, std::vector<uint8_t> raw_payload) {
        Value result(Kind::UnknownChoice);
        result.unknown_ordinal_ = ordinal;
        result.unknown_payload_ = std::move(raw_payload);
        return result;
    }

    Kind kind() const { return kind_; }
    bool isNull() const { return kind_ == Kind::Null; }

    bool asBool() const {
        requireKind(Kind::Bool, "boolean");
        return bool_value_;
    }
    int64_t asInteger() const {
        requireKind(Kind::Integer, "integer");
        return int_value_;
    }
    const std::vector<uint8_t>& asOctets() const {
        requireKind(Kind::Octets, "octet string");
        return octet_value_;
    }

    // Struct members, keyed by Field::name.
    bool hasMember(const std::string& name) const {
        requireKind(Kind::Struct, "structure");
        return members_.find(name) != members_.end();
    }
    Value& member(const std::string& name) {
        requireKind(Kind::Struct, "structure");
        auto it = members_.find(name);
        if (it == members_.end()) {
            throw PerError("value has no struct member '" + name + "'");
        }
        return *it->second;
    }
    const Value& member(const std::string& name) const {
        requireKind(Kind::Struct, "structure");
        auto it = members_.find(name);
        if (it == members_.end()) {
            throw PerError("value has no struct member '" + name + "'");
        }
        return *it->second;
    }
    void setMember(std::string name, Value value) {
        requireKind(Kind::Struct, "structure");
        members_[std::move(name)] = std::make_shared<Value>(std::move(value));
    }
    const std::map<std::string, std::shared_ptr<Value>>& members() const {
        requireKind(Kind::Struct, "structure");
        return members_;
    }

    // Known CHOICE alternative.
    const std::string& alternative() const {
        requireKind(Kind::Choice, "choice");
        return alternative_;
    }
    const Value& choiceValue() const {
        requireKind(Kind::Choice, "choice");
        if (!choice_value_) {
            throw PerError("choice value is empty");
        }
        return *choice_value_;
    }

    // Unknown extension CHOICE alternative captured for inspection/forwarding.
    uint64_t unknownOrdinal() const {
        requireKind(Kind::UnknownChoice, "unknown choice");
        return unknown_ordinal_;
    }
    const std::vector<uint8_t>& unknownPayload() const {
        requireKind(Kind::UnknownChoice, "unknown choice");
        return unknown_payload_;
    }

private:
    explicit Value(Kind kind) : kind_(kind) {}

    void requireKind(Kind expected, const char* what) const {
        if (kind_ != expected) {
            throw PerError("Value is not a " + std::string(what));
        }
    }

    Kind kind_;
    bool bool_value_ = false;
    int64_t int_value_ = 0;
    std::vector<uint8_t> octet_value_;
    std::map<std::string, std::shared_ptr<Value>> members_;
    std::string alternative_;
    std::shared_ptr<Value> choice_value_;
    uint64_t unknown_ordinal_ = 0;
    std::vector<uint8_t> unknown_payload_;
};

// ---------------------------------------------------------------------------
// Schema-driven PER codec. One Codec instance is bound to one variant; the
// schema itself is mode-independent. Thread-compatible for concurrent
// encode/decode calls on distinct buffers (no mutable state beyond Mode).
// ---------------------------------------------------------------------------
class Codec {
public:
    explicit Codec(Mode mode) : mode_(mode) {}

    Mode mode() const { return mode_; }

    std::vector<uint8_t> encode(const Schema& schema, const Value& value) const;
    Value decode(const Schema& schema, const std::vector<uint8_t>& data) const;

    // Bit-level entry points for embedding the kernel into an existing
    // bitstream (e.g. a larger signaling message).
    void encodeInto(BitWriter& writer, const Schema& schema, const Value& value) const;
    Value decodeFrom(BitReader& reader, const Schema& schema) const;

private:
    void encodeField(BitWriter& writer, const Field& field, const Value& value) const;
    Value decodeField(BitReader& reader, const Field& field) const;

    void encodeSequence(BitWriter& writer, const Schema& schema, const Value& value) const;
    Value decodeSequence(BitReader& reader, const Schema& schema) const;

    void encodeChoice(BitWriter& writer, const Schema& schema, const Value& value) const;
    Value decodeChoice(BitReader& reader, const Schema& schema) const;

    Mode mode_;
};

}  // namespace per
