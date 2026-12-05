#pragma once

#include <cstdint>
#include <string>

#include "mini_blobdb/blobdb.hpp"

namespace mini_blobdb {

// A small, dependency-free LZ77 sliding-window compressor. The wire format is
// a sequence of tokens:
//   literal  : control byte 0x00, raw byte follows
//   match    : control byte 0x01, uint16 distance (>=1), uint16 length (>=3)
// Incompressible input grows by one byte per literal, which the caller accepts
// because correctness (round trip + CRC) always takes priority over ratio.

std::string Lz77Compress(const std::string& input);
Status Lz77Decompress(const std::string& compressed, std::string* output);

// Convenience wrappers honoring the configured compression type.
Status EncodePayload(CompressionType type, const std::string& input,
                     CompressionType* stored_type, std::string* output);
Status DecodePayload(CompressionType stored_type,
                     const std::string& stored, std::string* output);

}  // namespace mini_blobdb
