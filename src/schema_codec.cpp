#include "per/schema.hpp"

#include <utility>

namespace per {

std::vector<uint8_t> Codec::encode(const Schema& schema, const Value& value) const {
    BitWriter writer;
    encodeInto(writer, schema, value);
    return writer.finish();
}

Value Codec::decode(const Schema& schema, const std::vector<uint8_t>& data) const {
    BitReader reader(data);
    Value result = decodeFrom(reader, schema);
    reader.checkZeroPaddingToEnd();
    return result;
}

void Codec::encodeInto(BitWriter& writer, const Schema& schema, const Value& value) const {
    if (schema.isChoice) {
        encodeChoice(writer, schema, value);
    } else {
        encodeSequence(writer, schema, value);
    }
}

Value Codec::decodeFrom(BitReader& reader, const Schema& schema) const {
    if (schema.isChoice) {
        return decodeChoice(reader, schema);
    }
    return decodeSequence(reader, schema);
}

void Codec::encodeField(BitWriter& writer, const Field& field, const Value& value) const {
    switch (field.type) {
        case FieldType::Bool:
            writer.writeBit(value.asBool());
            return;
        case FieldType::Integer:
            writeConstrainedInteger(writer, mode_, value.asInteger(),
                                    field.lower, field.upper);
            return;
        case FieldType::OctetString:
            writeOpenType(writer, mode_, value.asOctets());
            return;
        case FieldType::Sequence:
            if (!field.nested) {
                throw PerError("field '" + field.name + "' is a sequence without a schema");
            }
            encodeSequence(writer, *field.nested, value);
            return;
        case FieldType::Choice:
            if (!field.nested) {
                throw PerError("field '" + field.name + "' is a choice without a schema");
            }
            encodeChoice(writer, *field.nested, value);
            return;
    }
    throw PerError("field '" + field.name + "' has unknown type");
}

Value Codec::decodeField(BitReader& reader, const Field& field) const {
    switch (field.type) {
        case FieldType::Bool:
            return Value::boolean(reader.readBit());
        case FieldType::Integer:
            return Value::integer(readConstrainedInteger(reader, mode_,
                                                         field.lower, field.upper));
        case FieldType::OctetString:
            return Value::octets(readOpenType(reader, mode_));
        case FieldType::Sequence:
            if (!field.nested) {
                throw PerError("field '" + field.name + "' is a sequence without a schema");
            }
            return decodeSequence(reader, *field.nested);
        case FieldType::Choice:
            if (!field.nested) {
                throw PerError("field '" + field.name + "' is a choice without a schema");
            }
            return decodeChoice(reader, *field.nested);
    }
    throw PerError("field '" + field.name + "' has unknown type");
}

void Codec::encodeSequence(BitWriter& writer, const Schema& schema,
                            const Value& value) const {
    if (value.kind() != Value::Kind::Struct) {
        throw PerError("schema '" + schema.name + "' is a SEQUENCE but value is not a structure");
    }
    const auto& members = value.members();
    auto present = [&members](const Field& field) {
        return members.find(field.name) != members.end();
    };

    bool extensions_present = false;
    if (schema.extensible) {
        for (const Field& extension : schema.extensions) {
            if (present(extension)) {
                extensions_present = true;
                break;
            }
        }
        // Extension presence bit is the very first bit of an extensible SEQUENCE.
        writer.writeBit(extensions_present);
    }

    // Root optional-field presence bitmap, in root field order.
    for (const Field& field : schema.fields) {
        if (field.optional) {
            writer.writeBit(present(field));
        }
    }

    // Root field bodies in schema order; absent optional fields are skipped.
    for (const Field& field : schema.fields) {
        auto it = members.find(field.name);
        if (field.optional && it == members.end()) {
            continue;
        }
        if (it == members.end()) {
            throw PerError("missing required SEQUENCE field '" + field.name +
                           "' in schema '" + schema.name + "'");
        }
        encodeField(writer, field, *it->second);
    }

    if (!schema.extensible || !extensions_present) {
        return;
    }

    // The bitmap count is the number of extension additions known to this
    // encoder (including optional ones that are absent), encoded as a normally
    // small length with lower bound 1.
    if (schema.extensions.empty()) {
        throw PerError("schema '" + schema.name +
                       "' declares an extension section without extension fields");
    }
    for (const Field& extension : schema.extensions) {
        if (!extension.optional && !present(extension)) {
            throw PerError("required extension field '" + extension.name +
                           "' is missing while encoding extensions of '" +
                           schema.name + "'");
        }
    }
    writeSmallLength(writer, static_cast<uint64_t>(schema.extensions.size()));

    // Extension presence bitmap: one bit per extension addition, in order.
    for (const Field& extension : schema.extensions) {
        writer.writeBit(present(extension));
    }

    // Each present extension is encoded into its own bit buffer and wrapped as
    // a length-prefixed open type (octet-aligned in the ALIGNED variant).
    for (const Field& extension : schema.extensions) {
        auto it = members.find(extension.name);
        if (it == members.end()) {
            continue;
        }
        BitWriter extension_writer;
        encodeField(extension_writer, extension, *it->second);
        std::vector<uint8_t> payload = extension_writer.finish();
        writeOpenType(writer, mode_, payload);
    }
}

Value Codec::decodeSequence(BitReader& reader, const Schema& schema) const {
    Value result = Value::structure();

    bool extensions_present = false;
    if (schema.extensible) {
        extensions_present = reader.readBit();
    }

    // Root optional bitmap.
    std::vector<bool> optional_present;
    optional_present.reserve(schema.fields.size());
    for (const Field& field : schema.fields) {
        if (field.optional) {
            optional_present.push_back(reader.readBit());
        }
    }

    // Root field bodies.
    std::size_t optional_index = 0;
    for (const Field& field : schema.fields) {
        if (field.optional) {
            if (!optional_present[optional_index++]) {
                continue;
            }
        }
        result.setMember(field.name, decodeField(reader, field));
    }

    if (schema.extensible && extensions_present) {
        const uint64_t bitmap_count = readSmallLength(reader);
        if (bitmap_count > reader.remainingBits()) {
            throw PerError("extension bitmap count " + std::to_string(bitmap_count) +
                           " exceeds remaining stream");
        }

        std::vector<bool> presence(static_cast<std::size_t>(bitmap_count));
        for (uint64_t i = 0; i < bitmap_count; ++i) {
            presence[static_cast<std::size_t>(i)] = reader.readBit();
        }

        for (uint64_t i = 0; i < bitmap_count; ++i) {
            if (!presence[static_cast<std::size_t>(i)]) {
                continue;
            }
            if (i < schema.extensions.size()) {
                // Extension known to this schema version: decode its block.
                const Field& extension = schema.extensions[static_cast<std::size_t>(i)];
                std::vector<uint8_t> payload = readOpenType(reader, mode_);
                BitReader payload_reader(payload);
                Value decoded = decodeField(payload_reader, extension);
                payload_reader.checkZeroPaddingToEnd();
                result.setMember(extension.name, std::move(decoded));
            } else {
                // Unknown extension from a newer schema: the length prefix lets
                // an old decoder skip the whole block losslessly.
                skipOpenType(reader, mode_);
            }
        }
    }

    return result;
}

void Codec::encodeChoice(BitWriter& writer, const Schema& schema,
                          const Value& value) const {
    if (value.kind() != Value::Kind::Choice) {
        throw PerError("schema '" + schema.name + "' is a CHOICE but value is not a choice");
    }
    const std::string& selected = value.alternative();

    for (std::size_t i = 0; i < schema.fields.size(); ++i) {
        if (schema.fields[i].name != selected) {
            continue;
        }
        if (schema.extensible) {
            writer.writeBit(false);  // Extension presence bit: root alternative.
        }
        // Root index is a constrained whole number over the root alternatives.
        writeConstrainedInteger(writer, mode_, static_cast<int64_t>(i), 0,
                                static_cast<int64_t>(schema.fields.size() - 1));
        encodeField(writer, schema.fields[i], value.choiceValue());
        return;
    }

    for (std::size_t j = 0; j < schema.extensions.size(); ++j) {
        if (schema.extensions[j].name != selected) {
            continue;
        }
        if (!schema.extensible) {
            throw PerError("CHOICE alternative '" + selected +
                           "' is an extension but schema '" + schema.name + "' is not extensible");
        }
        writer.writeBit(true);  // Extension presence bit: extension alternative.
        // Extension ordinal restarts at 0 and uses the normally-small form.
        writeSmallNonNegative(writer, mode_, static_cast<uint64_t>(j));
        BitWriter extension_writer;
        encodeField(extension_writer, schema.extensions[j], value.choiceValue());
        writeOpenType(writer, mode_, extension_writer.finish());
        return;
    }

    throw PerError("CHOICE alternative '" + selected + "' is not defined in schema '" +
                   schema.name + "'");
}

Value Codec::decodeChoice(BitReader& reader, const Schema& schema) const {
    if (!schema.extensible) {
        if (schema.fields.empty()) {
            throw PerError("CHOICE schema '" + schema.name + "' has no alternatives");
        }
        const int64_t index = readConstrainedInteger(
            reader, mode_, 0, static_cast<int64_t>(schema.fields.size() - 1));
        const Field& alternative = schema.fields[static_cast<std::size_t>(index)];
        return Value::choice(alternative.name, decodeField(reader, alternative));
    }

    const bool is_extension = reader.readBit();
    if (!is_extension) {
        if (schema.fields.empty()) {
            throw PerError("extensible CHOICE schema '" + schema.name + "' has no root alternatives");
        }
        const int64_t index = readConstrainedInteger(
            reader, mode_, 0, static_cast<int64_t>(schema.fields.size() - 1));
        if (index < 0 || static_cast<std::size_t>(index) >= schema.fields.size()) {
            throw PerError("CHOICE root index " + std::to_string(index) + " out of range");
        }
        const Field& alternative = schema.fields[static_cast<std::size_t>(index)];
        return Value::choice(alternative.name, decodeField(reader, alternative));
    }

    const uint64_t ordinal = readSmallNonNegative(reader, mode_);
    if (ordinal < schema.extensions.size()) {
        const Field& alternative = schema.extensions[static_cast<std::size_t>(ordinal)];
        std::vector<uint8_t> payload = readOpenType(reader, mode_);
        BitReader payload_reader(payload);
        Value decoded = decodeField(payload_reader, alternative);
        payload_reader.checkZeroPaddingToEnd();
        return Value::choice(alternative.name, std::move(decoded));
    }

    // Unknown extension alternative: retain the wrapped payload so an old
    // decoder can skip or forward it without knowing its type.
    std::vector<uint8_t> payload = readOpenType(reader, mode_);
    return Value::unknownChoice(ordinal, std::move(payload));
}

}  // namespace per
