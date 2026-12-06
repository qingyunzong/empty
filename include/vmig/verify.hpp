#pragma once

#include "vmig/page_memory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vmig {

struct PageHashMismatch {
    PageId page = 0;
    std::array<std::uint8_t, kSha256DigestSize> source_digest{};
    std::array<std::uint8_t, kSha256DigestSize> target_digest{};
};

struct VerificationReport {
    bool ok = false;
    std::size_t page_count = 0;
    std::size_t matched_pages = 0;
    std::size_t mismatched_pages = 0;
    std::vector<PageId> mismatch_pages;
    std::vector<PageHashMismatch> details;

    std::array<std::uint8_t, kSha256DigestSize> source_full_memory_digest{};
    std::array<std::uint8_t, kSha256DigestSize> target_full_memory_digest{};
    bool full_memory_digest_match = false;
};

// Compares every guest page by its independent SHA-256 digest and also computes
// a streaming SHA-256 over the complete page-ordered memory image.
VerificationReport verifyAllPages(const GuestMemory& source, const GuestMemory& target);

} // namespace vmig
