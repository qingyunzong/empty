#include "vmig/verify.hpp"

#include <stdexcept>

namespace vmig {

VerificationReport verifyAllPages(const GuestMemory& source, const GuestMemory& target) {
    if (source.pageCount() != target.pageCount() ||
        source.pageSize() != target.pageSize()) {
        throw std::invalid_argument("source and target memory layouts differ");
    }

    VerificationReport report;
    report.page_count = source.pageCount();

    std::vector<std::uint8_t> page_buffer(source.pageSize());
    Sha256 source_memory_hasher;
    Sha256 target_memory_hasher;

    for (PageId page = 0; static_cast<std::size_t>(page) < report.page_count; ++page) {
        const auto source_digest = source.sha256Page(page);
        const auto target_digest = target.sha256Page(page);

        source.readPage(page, page_buffer.data());
        source_memory_hasher.update(page_buffer.data(), page_buffer.size());
        target.readPage(page, page_buffer.data());
        target_memory_hasher.update(page_buffer.data(), page_buffer.size());

        if (source_digest == target_digest) {
            ++report.matched_pages;
            continue;
        }

        ++report.mismatched_pages;
        report.mismatch_pages.push_back(page);
        if (report.details.size() < 16U) {
            PageHashMismatch detail;
            detail.page = page;
            detail.source_digest = source_digest;
            detail.target_digest = target_digest;
            report.details.push_back(detail);
        }
    }

    source_memory_hasher.finalize(report.source_full_memory_digest);
    target_memory_hasher.finalize(report.target_full_memory_digest);
    report.full_memory_digest_match =
        report.source_full_memory_digest == report.target_full_memory_digest;
    report.ok = report.mismatched_pages == 0U && report.full_memory_digest_match;
    return report;
}

} // namespace vmig
