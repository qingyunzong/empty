// Minimal end-to-end demonstration of the runtime schema-driven PER kernel.
// Build with the project CMake target `per_example`, or directly with:
//   g++ -std=c++17 -Iinclude examples/basic_usage.cpp src/per_codec.cpp
//       src/schema_codec.cpp -o per_example

#include "per/hex.hpp"
#include "per/per.hpp"

#include <iostream>

using namespace per;

int main() {
    // Runtime schema for a small signaling message:
    //   Signal ::= SEQUENCE {
    //     kind   INTEGER (0..15),
    //     ack    BOOLEAN OPTIONAL,
    //     payload OCTET STRING,
    //     ...,
    //     trace  INTEGER (0..7) OPTIONAL
    //   }
    Schema schema;
    schema.name = "Signal";
    schema.extensible = true;
    schema.fields = {
        {"kind", FieldType::Integer, false, 0, 15, nullptr},
        {"ack", FieldType::Bool, true, 0, 0, nullptr},
        {"payload", FieldType::OctetString, false, 0, 0, nullptr},
    };
    schema.extensions = {
        {"trace", FieldType::Integer, true, 0, 7, nullptr},
    };

    Value message = Value::structure();
    message.setMember("kind", Value::integer(10));
    message.setMember("ack", Value::boolean(true));
    message.setMember("payload", Value::octets(std::vector<uint8_t>{0xDE, 0xAD, 0xBE, 0xEF}));
    message.setMember("trace", Value::integer(5));

    for (Mode mode : {Mode::Aligned, Mode::Unaligned}) {
        Codec codec(mode);
        std::vector<uint8_t> wire = codec.encode(schema, message);
        std::cout << modeName(mode) << " wire (" << wire.size()
                  << " octets): " << toHex(wire) << "\n";

        Value decoded = codec.decode(schema, wire);
        std::cout << "  kind=" << decoded.member("kind").asInteger()
                  << " ack=" << (decoded.member("ack").asBool() ? "true" : "false")
                  << " payload=" << toHex(decoded.member("payload").asOctets())
                  << " trace=" << decoded.member("trace").asInteger() << "\n";
    }

    // Malformed streams are reported as per::PerError instead of crashing.
    Codec aligned(Mode::Aligned);
    try {
        aligned.decode(schema, parseHex("FF FF FF"));
    } catch (const PerError& error) {
        std::cout << "malformed stream rejected: " << error.what() << "\n";
    }
    return 0;
}
