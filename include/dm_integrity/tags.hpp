#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dm_integrity {

// Per-logical-sector integrity tag calculator. Implementations must be
// stateless across sectors (the same sector bytes always yield the same tag).
class ITagCalculator {
public:
    virtual ~ITagCalculator() = default;

    // Exact tag length in bytes stored in the interleaved metadata region.
    virtual uint32_t tag_size() const = 0;
    virtual std::string name() const = 0;

    // Computes the tag for one logical sector of exactly sector_size bytes.
    // `tag_out` must point to at least tag_size() bytes.
    virtual void compute(const uint8_t* sector_data, uint32_t sector_size,
                         uint8_t* tag_out) const = 0;

    std::vector<uint8_t> compute_vector(const uint8_t* sector_data, uint32_t sector_size) const;
};

// CRC32C (Castagnoli) tag, 4 bytes, little-endian. The default dm-integrity
// style tag for performance-sensitive virtual devices.
class Crc32cTagCalculator final : public ITagCalculator {
public:
    uint32_t tag_size() const override { return 4; }
    std::string name() const override { return "crc32c"; }
    void compute(const uint8_t* sector_data, uint32_t sector_size,
                 uint8_t* tag_out) const override;
};

// Keyed HMAC-SHA256 tag with configurable truncation (1..32 bytes).
// truncate=16 gives the common 128-bit truncated HMAC tag; truncate=32 is the
// full SHA-256 MAC.
class HmacSha256TagCalculator final : public ITagCalculator {
public:
    HmacSha256TagCalculator(std::vector<uint8_t> key, uint32_t truncate_bytes = 32);

    uint32_t tag_size() const override { return truncate_bytes_; }
    std::string name() const override { return "hmac-sha256-truncated"; }
    void compute(const uint8_t* sector_data, uint32_t sector_size,
                 uint8_t* tag_out) const override;

private:
    std::vector<uint8_t> key_;
    uint32_t truncate_bytes_;
};

std::unique_ptr<ITagCalculator> make_tag_calculator(const std::string& name,
                                                  uint32_t tag_size,
                                                  const std::vector<uint8_t>& hmac_key = {});

}  // namespace dm_integrity
