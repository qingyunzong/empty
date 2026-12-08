#pragma once

#include "sqlite_recovery/diagnostic.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace sqlite_recovery {

// SQLite's Huffman-style varint is at most nine bytes. The first eight bytes
// carry seven bits each and the optional ninth byte carries eight bits.
struct Varint {
    std::uint64_t value = 0;
    std::uint8_t bytes = 0;
};

struct DecodedVarint {
    Varint varint;
    std::uint32_t next_offset = 0;
};

[[nodiscard]] Result<DecodedVarint> read_varint(std::span<const std::uint8_t> data,
                                                std::uint32_t offset,
                                                Diagnostic location = {});

// A bounded variant used for payload sizes and serial-type codes. It rejects
// nine-byte encodings whose decoded value cannot be represented by max_value
// before any division, allocation or loop is derived from the value.
[[nodiscard]] Result<DecodedVarint> read_varint_bounded(std::span<const std::uint8_t> data,
                                                        std::uint32_t offset,
                                                        std::uint64_t max_value,
                                                        Diagnostic location = {});

} // namespace sqlite_recovery
