#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace testutil {

inline void put_u16(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}

inline void put_u32(std::uint8_t* p, std::uint32_t v) noexcept {
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = static_cast<std::uint8_t>(v >> (8u * i));
    }
}

inline void put_u64(std::uint8_t* p, std::uint64_t v) noexcept {
    for (unsigned i = 0; i < 8; ++i) {
        p[i] = static_cast<std::uint8_t>(v >> (8u * i));
    }
}

// Force the byte sum over [begin, end) to 0 mod 256 by patching checksum_pos.
inline void apply_checksum(std::uint8_t* begin, std::size_t length,
                           std::size_t checksum_pos) noexcept {
    unsigned int sum = 0;
    for (std::size_t i = 0; i < length; ++i) {
        sum += begin[i];
    }
    sum -= begin[checksum_pos];
    begin[checksum_pos] = static_cast<std::uint8_t>((256U - (sum & 0xFFU)) & 0xFFU);
}

// Build a well-formed 31-byte SMBIOS 2.x entry point.
inline std::vector<std::uint8_t> make_entry_2x(
    std::uint16_t table_size, std::uint16_t structure_count,
    std::uint16_t max_structure_size = 0x200,
    std::uint8_t major = 2, std::uint8_t minor = 7,
    std::uint32_t table_address = 0x000F0000U) {
    std::vector<std::uint8_t> e(0x1F, 0);
    std::memcpy(e.data(), "_SM_", 4);
    e[0x04] = 0; // entry-point checksum placeholder
    e[0x05] = 0x1F;
    e[0x06] = major;
    e[0x07] = minor;
    put_u16(e.data() + 0x08, max_structure_size);
    std::memcpy(e.data() + 0x0F, "_DMI_", 5); // occupies 0x0F..0x13
    e[0x14] = 0; // DMI revision
    e[0x15] = 0; // intermediate checksum placeholder
    put_u16(e.data() + 0x16, table_size);
    put_u32(e.data() + 0x18, table_address);
    put_u16(e.data() + 0x1C, structure_count);
    apply_checksum(e.data() + 0x0F, 0x0F, 0x06);
    apply_checksum(e.data(), 0x1F, 0x04);
    return e;
}

// Build a well-formed 24-byte SMBIOS 3.x entry point.
inline std::vector<std::uint8_t> make_entry_3x(
    std::uint32_t table_size,
    std::uint64_t table_address = 0x00000000000F0000ULL,
    std::uint8_t major = 3, std::uint8_t minor = 0) {
    std::vector<std::uint8_t> e(0x18, 0);
    std::memcpy(e.data(), "_SM3_", 5);
    e[0x06] = 0x18;
    e[0x07] = major;
    e[0x08] = minor;
    put_u32(e.data() + 0x0C, table_size);
    put_u64(e.data() + 0x10, table_address);
    apply_checksum(e.data(), 0x18, 0x05);
    return e;
}

// Fluent builder for a compact SMBIOS structure table.
class TableBuilder {
public:
    // Append one structure. `strings` are NUL-delimited; an empty string
    // list emits the empty-string-set marker (single double NUL).
    TableBuilder& structure(std::uint8_t type, std::uint16_t handle,
                            std::uint8_t formatted_length,
                            const std::vector<std::string>& strings = {}) {
        if (formatted_length < 4) {
            formatted_length = 4;
        }
        std::vector<std::uint8_t> s(formatted_length, 0);
        s[0] = type;
        s[1] = formatted_length;
        put_u16(s.data() + 2, handle);
        bytes_.insert(bytes_.end(), s.begin(), s.end());
        if (strings.empty()) {
            bytes_.push_back(0); // empty string set: single double NUL
            bytes_.push_back(0);
        } else {
            for (const auto& str : strings) {
                bytes_.insert(bytes_.end(), str.begin(), str.end());
                bytes_.push_back(0);
            }
            bytes_.push_back(0); // second NUL closes the string area
        }
        return *this;
    }

    TableBuilder& raw(const std::vector<std::uint8_t>& data) {
        bytes_.insert(bytes_.end(), data.begin(), data.end());
        return *this;
    }

    TableBuilder& bytes(const std::string& data) {
        bytes_.insert(bytes_.end(), data.begin(), data.end());
        return *this;
    }

    TableBuilder& pad(std::size_t count, std::uint8_t value = 0) {
        bytes_.insert(bytes_.end(), count, value);
        return *this;
    }

    std::vector<std::uint8_t> build() const { return bytes_; }
    std::size_t size() const { return bytes_.size(); }

private:
    std::vector<std::uint8_t> bytes_;
};

inline TableBuilder valid_table() {
    TableBuilder b;
    b.structure(1, 0x0001, 0x1B, {"System Manufacturer", "Product Name"});
    b.structure(2, 0x0002, 8, {"Baseboard Maker"});
    b.structure(127, 0xFFFF, 4);
    return b;
}

// Deterministic LCG for hostile-input generation.
class Rng {
public:
    explicit Rng(std::uint64_t seed = 0x123456789ABCDEF0ULL) : state_(seed) {}

    std::uint64_t next() noexcept {
        state_ = state_ * 6364136223846793005ULL + 1442695040888963407ULL;
        return state_;
    }

    std::uint8_t byte() noexcept {
        return static_cast<std::uint8_t>(next() >> 40);
    }

private:
    std::uint64_t state_;
};

} // namespace testutil
