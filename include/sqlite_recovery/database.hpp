#pragma once

#include "sqlite_recovery/page.hpp"
#include "sqlite_recovery/record.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace sqlite_recovery {

class Database {
public:
    static Result<Database> open(std::filesystem::path path, const OpenOptions& options = {});
    static Result<Database> open_memory(std::vector<std::uint8_t> bytes,
                                        const OpenOptions& options = {});

    Database(Database&& other) noexcept;
    Database& operator=(Database&& other) noexcept;
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    [[nodiscard]] const DatabaseHeader& header() const noexcept;
    [[nodiscard]] const OpenOptions& options() const noexcept;
    [[nodiscard]] std::uint32_t page_size() const noexcept;
    [[nodiscard]] std::uint32_t usable_size() const noexcept;
    [[nodiscard]] std::uint32_t page_count() const noexcept;
    [[nodiscard]] std::uint64_t file_size() const noexcept;
    [[nodiscard]] std::uint64_t file_offset(std::uint32_t page, std::uint32_t in_page = 0) const;

    [[nodiscard]] Result<PageRef> page(std::uint32_t page_number);
    [[nodiscard]] Result<BtreePage> btree_page(std::uint32_t page_number);
    [[nodiscard]] Result<CellInfo> cell(std::uint32_t page_number, std::uint16_t cell_index);
    [[nodiscard]] Result<CellInfo> cell(const BtreePage& page, std::uint16_t cell_index);
    [[nodiscard]] Result<RecoveredPayload> payload(const CellInfo& cell);
    [[nodiscard]] Result<RecoveredRecord> record(const CellInfo& cell,
                                                 const DecodeOptions& options = {});

    using PageVisitor = std::function<Status(const PageRef&)>;
    [[nodiscard]] Result<ScanStats> scan_pages(const PageVisitor& visitor = {});

    [[nodiscard]] std::uint64_t cache_bytes() const noexcept;
    [[nodiscard]] std::uint64_t peak_cache_bytes() const noexcept;
    [[nodiscard]] std::uint64_t cache_hits() const noexcept;
    [[nodiscard]] std::uint64_t cache_misses() const noexcept;
    [[nodiscard]] std::uint64_t cache_evictions() const noexcept;

private:
    class Impl;
    explicit Database(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace sqlite_recovery
