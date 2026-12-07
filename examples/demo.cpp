// Small end-to-end demonstration of the gvkernel API: build a bus-style
// message (a{sv} dict of string -> variant), validate it, inspect it through
// the zero-copy accessor and print the canonical wire bytes.

#include "gv/gv.hpp"

#include <cstdio>

using namespace gv;

int main() {
  Value message = Value::array({
      Value::dict_entry(Value::string("method"),
                         Value::variant("s", Value::string("Ping"))),
      Value::dict_entry(Value::string("count"),
                        Value::variant("u", Value::uint32(7))),
      Value::dict_entry(Value::string("flags"),
                        Value::variant("as", Value::array({
                                                  Value::string("urgent"),
                                                  Value::string("retry"),
                                              }))),
  });

  const std::string signature = "a{sv}";
  PackResult packed = pack_signature(signature, message);
  if (!packed.ok) {
    std::fprintf(stderr, "pack failed: %s\n", packed.error.c_str());
    return 1;
  }

  ParseResult type = parse_type(signature);
  ValidationReport report = validate(ByteSpan(packed.bytes), type.type);
  std::printf("signature: %s\n", signature.c_str());
  std::printf("wire (%zu bytes): %s\n", packed.bytes.size(),
              to_hex(packed.bytes).c_str());
  std::printf("normal-form validation: %s\n",
              report.ok ? "OK" : (std::string("REJECTED: ") + report.message).c_str());
  if (!report.ok) return 1;

  DecodeResult decoded = decode_value(ByteSpan(packed.bytes), type.type);
  std::printf("round-trip decode: %s\n",
              decoded.ok && decoded.value == message ? "MATCH" : "MISMATCH");

  // Zero-copy O(1) access: read the second dict entry's variant and its
  // inner uint32 directly from the wire buffer.
  Reader root(ByteSpan(packed.bytes), type.type);
  ArrayReader dict = root.array();
  Reader entry = dict.at(1);
  TupleReader kv = entry.tuple();
  VariantReader variant = kv.at(1).variant();
  Reader inner = variant.value();
  std::uint32_t count = 0;
  inner.read_u32(count);
  std::printf("zero-copy dict[1].value -> u32 = %u\n", count);
  return decoded.ok && decoded.value == message && count == 7 ? 0 : 1;
}
