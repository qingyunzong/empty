#include "internal.hpp"

#include "sqlite_recovery/database.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <list>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sqlite_recovery {

namespace {

constexpr std::size_t kSqliteHeaderPrefix = 100u;

std::string errno_detail(const char* operation) {
    return std::string(operation) + ": " + std::strerror(errno);
}

Diagnostic range_error(ErrorCode code,
                       std::uint32_t page,
                       std::uint32_t page_offset,
                       std::uint64_t file_offset,
                       std::string detail) {
    Diagnostic diagnostic = make_diagnostic(code, page, page_offset, std::move(detail),
                                            kNoCell);
    diagnostic.file_offset = file_offset;
    return diagnostic;
}

struct Source {
    int fd = -1;
    std::vector<std::uint8_t> memory;
    std::uint64_t size = 0;
    bool in_memory = false;

    Source() = default;
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;
    Source(Source&& other) noexcept
        : fd(std::exchange(other.fd, -1)),
          memory(std::move(other.memory)),
          size(other.size),
          in_memory(other.in_memory) {}
    Source& operator=(Source&& other) noexcept {
        if (this != &other) {
            if (fd >= 0) {
                ::close(fd);
            }
            fd = std::exchange(other.fd, -1);
            memory = std::move(other.memory);
            size = other.size;
            in_memory = other.in_memory;
        }
        return *this;
    }
    ~Source() {
        if (fd >= 0) {
            ::close(fd);
        }
    }

    [[nodiscard]] Result<std::vector<std::uint8_t>> read(std::uint64_t offset,
                                                         std::uint32_t length,
                                                         std::uint32_t page = 0) const {
        std::vector<std::uint8_t> result(length);
        if (length == 0u) {
            return result;
        }
        if (offset > size || static_cast<std::uint64_t>(length) > size - offset) {
            return range_error(
                in_memory ? ErrorCode::page_out_of_range : ErrorCode::truncated_page, page, 0,
                offset, "requested byte range is beyond the physical file");
        }

        if (in_memory) {
            std::copy_n(memory.data() + static_cast<std::size_t>(offset), length,
                        result.data());
            return result;
        }

        std::size_t done = 0u;
        while (done < length) {
            const ssize_t got = ::pread(fd, result.data() + done,
                                        static_cast<std::size_t>(length) - done,
                                        static_cast<off_t>(offset + done));
            if (got < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return range_error(ErrorCode::io_error, page, 0, offset + done,
                                   errno_detail("pread"));
            }
            if (got == 0) {
                return range_error(ErrorCode::short_read, page, 0, offset + done,
                                   "unexpected end of file while reading page");
            }
            done += static_cast<std::size_t>(got);
        }
        return result;
    }
};

} // namespace

class Database::Impl {
public:
    static Result<std::unique_ptr<Impl>> open_file(const std::filesystem::path& path,
                                                   const OpenOptions& options) {
        auto options_error = validate_options(options);
        if (!options_error.ok()) {
            return options_error.diagnostic();
        }

        Source source;
        source.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (source.fd < 0) {
            return range_error(ErrorCode::io_error, 0, 0, 0,
                               errno_detail("open"));
        }

        struct stat st {};
        if (::fstat(source.fd, &st) != 0) {
            return range_error(ErrorCode::io_error, 0, 0, 0,
                               errno_detail("fstat"));
        }
        if (!S_ISREG(st.st_mode)) {
            return range_error(ErrorCode::invalid_argument, 0, 0, 0,
                               "database path is not a regular file");
        }
        source.size = static_cast<std::uint64_t>(st.st_size);

        if (source.size < kSqliteHeaderPrefix) {
            return range_error(ErrorCode::file_too_small, 1, 0, 0,
                               "file is smaller than the SQLite header");
        }
        auto prefix = source.read(0, static_cast<std::uint32_t>(kSqliteHeaderPrefix), 1);
        if (!prefix) {
            return prefix.diagnostic();
        }
        auto header = detail::parse_database_header(prefix.value(), 0);
        if (!header) {
            return header.diagnostic();
        }
        if (source.size < header.value().page_size) {
            return range_error(ErrorCode::file_too_small, 1, 0, 0,
                               "file is shorter than one database page");
        }

        return std::unique_ptr<Impl>(
            new Impl(std::move(source), std::move(header).value(), options));
    }

    static Result<std::unique_ptr<Impl>> open_memory(std::vector<std::uint8_t> bytes,
                                                     const OpenOptions& options) {
        auto options_error = validate_options(options);
        if (!options_error.ok()) {
            return options_error.diagnostic();
        }

        Source source;
        source.in_memory = true;
        source.size = bytes.size();
        source.memory = std::move(bytes);
        if (source.size < kSqliteHeaderPrefix) {
            return range_error(ErrorCode::file_too_small, 1, 0, 0,
                               "buffer is smaller than the SQLite header");
        }
        auto header = detail::parse_database_header(
            std::span<const std::uint8_t>(source.memory).first(kSqliteHeaderPrefix), 0);
        if (!header) {
            return header.diagnostic();
        }
        if (source.size < header.value().page_size) {
            return range_error(ErrorCode::file_too_small, 1, 0, 0,
                               "buffer is shorter than one database page");
        }

        return std::unique_ptr<Impl>(
            new Impl(std::move(source), std::move(header).value(), options));
    }

    Impl(Source source, DatabaseHeader header, OpenOptions options)
        : source_(std::move(source)),
          header_(header),
          options_(options),
          cache_limit_(options.cache_bytes) {
        const std::uint64_t pages = source_.size / header_.page_size;
        page_count_ = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(pages, std::numeric_limits<std::uint32_t>::max()));
    }

    [[nodiscard]] const DatabaseHeader& header() const noexcept { return header_; }
    [[nodiscard]] const OpenOptions& options() const noexcept { return options_; }
    [[nodiscard]] std::uint32_t page_size() const noexcept { return header_.page_size; }
    [[nodiscard]] std::uint32_t usable_size() const noexcept { return header_.usable_size; }
    [[nodiscard]] std::uint32_t page_count() const noexcept { return page_count_; }
    [[nodiscard]] std::uint64_t file_size() const noexcept { return source_.size; }

    [[nodiscard]] std::uint64_t file_offset(std::uint32_t page,
                                            std::uint32_t in_page = 0) const noexcept {
        if (page == 0u) {
            return 0u;
        }
        return (static_cast<std::uint64_t>(page) - 1u) * header_.page_size + in_page;
    }

    [[nodiscard]] Result<PageRef> page(std::uint32_t page_number) {
        if (page_number == 0u || page_number > page_count_) {
            return range_error(ErrorCode::page_out_of_range, page_number, 0,
                               file_offset(page_number),
                               "page number is outside the physical database");
        }

        {
            std::lock_guard lock(mutex_);
            const auto found = cache_.find(page_number);
            if (found != cache_.end()) {
                lru_.splice(lru_.begin(), lru_, found->second.lru_position);
                ++cache_hits_;
                return PageRef(found->second.page);
            }
            ++cache_misses_;
        }

        auto read = source_.read(file_offset(page_number), header_.page_size, page_number);
        if (!read) {
            return read.diagnostic();
        }

        auto frame = std::make_shared<Page>();
        frame->number = page_number;
        frame->size = header_.page_size;
        frame->bytes = std::move(read).value();

        std::lock_guard lock(mutex_);
        const auto found = cache_.find(page_number);
        if (found != cache_.end()) {
            // A concurrent reader inserted the same page first.
            lru_.splice(lru_.begin(), lru_, found->second.lru_position);
            ++cache_hits_;
            return PageRef(found->second.page);
        }

        if (cache_limit_ >= frame->bytes.size()) {
            while (!lru_.empty() && cache_bytes_ + frame->bytes.size() > cache_limit_) {
                const std::uint32_t victim = lru_.back();
                const auto victim_entry = cache_.find(victim);
                if (victim_entry != cache_.end()) {
                    cache_bytes_ -= victim_entry->second.page->bytes.size();
                    cache_.erase(victim_entry);
                    ++cache_evictions_;
                }
                lru_.pop_back();
            }
            if (cache_bytes_ + frame->bytes.size() <= cache_limit_) {
                lru_.push_front(page_number);
                CacheEntry entry;
                entry.page = frame;
                entry.lru_position = lru_.begin();
                cache_.emplace(page_number, std::move(entry));
                cache_bytes_ += frame->bytes.size();
                peak_cache_bytes_ = std::max(peak_cache_bytes_, cache_bytes_);
            }
        }
        return PageRef(std::move(frame));
    }

    [[nodiscard]] Result<BtreePage> btree_page(std::uint32_t page_number) {
        auto page_ref = page(page_number);
        if (!page_ref) {
            return page_ref.diagnostic();
        }
        return detail::parse_btree_page(std::move(page_ref).value(), header_.usable_size,
                                        options_.max_payload_bytes,
                                        file_offset(page_number));
    }

    [[nodiscard]] Result<CellInfo> cell(std::uint32_t page_number,
                                        std::uint16_t cell_index) {
        auto btree = btree_page(page_number);
        if (!btree) {
            return btree.diagnostic();
        }
        return detail::parse_cell_at(btree.value(), cell_index, header_.usable_size,
                                     options_.max_payload_bytes,
                                     file_offset(page_number));
    }

    [[nodiscard]] Result<CellInfo> cell(const BtreePage& page, std::uint16_t cell_index) {
        return detail::parse_cell_at(page, cell_index, header_.usable_size,
                                     options_.max_payload_bytes,
                                     file_offset(page.page.number()));
    }

    [[nodiscard]] Result<RecoveredPayload> payload(const CellInfo& cell) {
        if (!cell.page.valid()) {
            return range_error(ErrorCode::invalid_argument, cell.page_number, cell.offset,
                               file_offset(cell.page_number, cell.offset),
                               "cell has no backing page");
        }
        if (cell.payload_size > options_.max_payload_bytes) {
            return range_error(ErrorCode::payload_too_large, cell.page_number,
                               cell.local_payload_offset,
                               file_offset(cell.page_number, cell.local_payload_offset),
                               "declared payload " + std::to_string(cell.payload_size) +
                                   " exceeds the configured limit " +
                                   std::to_string(options_.max_payload_bytes));
        }

        const std::uint64_t maximum_overlap_bytes =
            static_cast<std::uint64_t>(cell.local_payload_size) +
            (static_cast<std::uint64_t>(page_count_) - 1u) *
                (static_cast<std::uint64_t>(header_.usable_size) - 4u);
        if (cell.payload_size > maximum_overlap_bytes) {
            return range_error(ErrorCode::payload_too_large, cell.page_number,
                               cell.local_payload_offset,
                               file_offset(cell.page_number, cell.local_payload_offset),
                               "declared payload cannot fit in the physical database");
        }

        RecoveredPayload recovered;
        recovered.bytes.resize(static_cast<std::size_t>(cell.payload_size));
        recovered.segments.reserve(
            1u + static_cast<std::size_t>(
                     (cell.payload_size - cell.local_payload_size) /
                     std::max<std::uint64_t>(1u, header_.usable_size - 4u)));

        const auto& page_bytes = cell.page.bytes();
        if (cell.local_payload_size != 0u) {
            if (static_cast<std::uint64_t>(cell.local_payload_offset) +
                    cell.local_payload_size >
                header_.usable_size) {
                return range_error(ErrorCode::cell_extent_overflow, cell.page_number,
                                   cell.local_payload_offset,
                                   file_offset(cell.page_number,
                                               cell.local_payload_offset),
                                   "local payload extends beyond usable page");
            }
            std::copy_n(page_bytes.data() + cell.local_payload_offset,
                        cell.local_payload_size, recovered.bytes.data());
            recovered.segments.push_back(
                PayloadSegment{cell.page_number, cell.local_payload_offset,
                               cell.local_payload_size, true});
        }

        std::uint64_t remaining = cell.payload_size - cell.local_payload_size;
        if (remaining == 0u) {
            return recovered;
        }
        if (!cell.has_overflow) {
            return range_error(ErrorCode::payload_truncated, cell.page_number, cell.offset,
                               file_offset(cell.page_number, cell.offset),
                               "payload requires overflow bytes but no chain was found");
        }

        const std::uint32_t first_link_offset =
            cell.local_payload_offset + cell.local_payload_size;
        std::uint32_t current = cell.first_overflow_page;
        std::uint32_t link_page = cell.page_number;
        std::uint32_t link_page_offset = first_link_offset;
        if (current == 0u) {
            return range_error(ErrorCode::overflow_chain_truncated, link_page,
                               link_page_offset,
                               file_offset(link_page, link_page_offset),
                               "overflow chain begins with page 0");
        }
        if (current == 1u || current > page_count_) {
            return range_error(ErrorCode::overflow_page_out_of_range, link_page,
                               link_page_offset,
                               file_offset(link_page, link_page_offset),
                               "overflow page " + std::to_string(current) +
                                   " is outside the physical database");
        }
        if (current == cell.page_number) {
            return range_error(ErrorCode::overflow_page_reused, link_page,
                               link_page_offset,
                               file_offset(link_page, link_page_offset),
                               "overflow pointer points back to its B-tree page");
        }

        std::unordered_set<std::uint32_t> visited;
        std::size_t write_offset = cell.local_payload_size;
        while (remaining != 0u) {
            if (current == 0u) {
                return range_error(ErrorCode::overflow_chain_truncated, link_page,
                                   link_page_offset,
                                   file_offset(link_page, link_page_offset),
                                   "overflow chain ended with bytes still required");
            }
            if (current == 1u || current > page_count_) {
                return range_error(ErrorCode::overflow_page_out_of_range, link_page,
                                   link_page_offset,
                                   file_offset(link_page, link_page_offset),
                                   "overflow page " + std::to_string(current) +
                                       " is outside the physical database");
            }
            if (!visited.insert(current).second) {
                return range_error(ErrorCode::overflow_chain_cycle, link_page,
                                   link_page_offset,
                                   file_offset(link_page, link_page_offset),
                                   "overflow chain revisits page " +
                                       std::to_string(current));
            }

            auto overflow_page = page(current);
            if (!overflow_page) {
                Diagnostic diagnostic = overflow_page.diagnostic();
                diagnostic.page = current;
                diagnostic.file_offset = file_offset(current);
                return diagnostic;
            }

            const auto& overflow_bytes = overflow_page.value().bytes();
            const std::uint32_t next =
                (static_cast<std::uint32_t>(overflow_bytes[0]) << 24u) |
                (static_cast<std::uint32_t>(overflow_bytes[1]) << 16u) |
                (static_cast<std::uint32_t>(overflow_bytes[2]) << 8u) |
                static_cast<std::uint32_t>(overflow_bytes[3]);
            const std::uint64_t available =
                static_cast<std::uint64_t>(header_.usable_size) - 4u;
            const std::uint64_t take = std::min(remaining, available);
            if (take != 0u) {
                std::copy_n(overflow_bytes.data() + 4u, static_cast<std::size_t>(take),
                            recovered.bytes.data() + write_offset);
                recovered.segments.push_back(
                    PayloadSegment{current, 4u, static_cast<std::uint32_t>(take), false});
                write_offset += static_cast<std::size_t>(take);
                remaining -= take;
            }

            const std::uint32_t previous = current;
            link_page = current;
            link_page_offset = 0u;

            if (remaining == 0u) {
                // A completed chain may still expose an immediate self-loop.
                if (next == previous) {
                    return range_error(ErrorCode::overflow_chain_cycle, link_page,
                                       link_page_offset, file_offset(link_page),
                                       "terminal overflow page self-references");
                }
                break;
            }
            current = next;
        }

        return recovered;
    }

    [[nodiscard]] Result<RecoveredRecord> record(const CellInfo& cell,
                                                 const DecodeOptions& decode_options) {
        auto payload_result = payload(cell);
        if (!payload_result) {
            return payload_result.diagnostic();
        }

        const SourceLocation location{
            file_offset(cell.page_number, cell.offset),
            cell.page_number,
            cell.offset,
            cell.cell_index,
            0u,
        };
        auto decoded = decode_record(payload_result.value().bytes, decode_options, location);
        if (!decoded) {
            return decoded.diagnostic();
        }

        RecoveredRecord result;
        result.page = cell.page_number;
        result.cell_index = cell.cell_index;
        result.has_rowid = cell.has_rowid;
        result.rowid = cell.rowid;
        result.payload = std::move(payload_result).value();
        result.record = std::move(decoded).value();
        return result;
    }

    [[nodiscard]] Result<ScanStats> scan_pages(const PageVisitor& visitor) {
        const std::uint64_t hits_before = cache_hits_;
        const std::uint64_t misses_before = cache_misses_;
        const std::uint64_t evictions_before = cache_evictions_;

        ScanStats stats;
        for (std::uint32_t page_number = 1u; page_number <= page_count_; ++page_number) {
            auto page_ref = page(page_number);
            if (!page_ref) {
                return page_ref.diagnostic();
            }
            ++stats.pages_visited;
            stats.bytes_visited += page_ref.value().size();
            if (visitor) {
                Status status = visitor(page_ref.value());
                if (!status.ok()) {
                    Diagnostic diagnostic = status.diagnostic();
                    if (diagnostic.page == 0u) {
                        diagnostic.page = page_number;
                    }
                    if (diagnostic.file_offset == 0u) {
                        diagnostic.file_offset = file_offset(page_number);
                    }
                    return diagnostic;
                }
            }
        }

        std::lock_guard lock(mutex_);
        stats.cache_hits = cache_hits_ - hits_before;
        stats.cache_misses = cache_misses_ - misses_before;
        stats.cache_evictions = cache_evictions_ - evictions_before;
        stats.peak_cache_bytes = peak_cache_bytes_;
        return stats;
    }

    [[nodiscard]] std::uint64_t cache_bytes() const noexcept {
        std::lock_guard lock(mutex_);
        return cache_bytes_;
    }
    [[nodiscard]] std::uint64_t peak_cache_bytes() const noexcept {
        std::lock_guard lock(mutex_);
        return peak_cache_bytes_;
    }
    [[nodiscard]] std::uint64_t cache_hits() const noexcept {
        std::lock_guard lock(mutex_);
        return cache_hits_;
    }
    [[nodiscard]] std::uint64_t cache_misses() const noexcept {
        std::lock_guard lock(mutex_);
        return cache_misses_;
    }
    [[nodiscard]] std::uint64_t cache_evictions() const noexcept {
        std::lock_guard lock(mutex_);
        return cache_evictions_;
    }

private:
    struct CacheEntry {
        std::shared_ptr<const Page> page;
        std::list<std::uint32_t>::iterator lru_position;
    };

    static Status validate_options(const OpenOptions& options) {
        if (options.cache_bytes > kMaxCacheBytes) {
            return make_diagnostic(ErrorCode::invalid_argument, 0, 0,
                                   "cache budget exceeds the hard 8 MiB limit");
        }
        if (options.max_payload_bytes == 0u) {
            return make_diagnostic(ErrorCode::invalid_argument, 0, 0,
                                   "max_payload_bytes must be non-zero");
        }
        if (options.max_btree_depth == 0u) {
            return make_diagnostic(ErrorCode::invalid_argument, 0, 0,
                                   "max_btree_depth must be non-zero");
        }
        if (options.max_btree_pages == 0u) {
            return make_diagnostic(ErrorCode::invalid_argument, 0, 0,
                                   "max_btree_pages must be non-zero");
        }
        return {};
    }

    Source source_;
    DatabaseHeader header_;
    OpenOptions options_;
    std::uint32_t page_count_ = 0;

    mutable std::mutex mutex_;
    std::list<std::uint32_t> lru_;
    std::unordered_map<std::uint32_t, CacheEntry> cache_;
    std::size_t cache_limit_ = 0u;
    std::uint64_t cache_bytes_ = 0;
    std::uint64_t peak_cache_bytes_ = 0;
    std::uint64_t cache_hits_ = 0;
    std::uint64_t cache_misses_ = 0;
    std::uint64_t cache_evictions_ = 0;
};

Result<Database> Database::open(std::filesystem::path path, const OpenOptions& options) {
    auto impl = Impl::open_file(path, options);
    if (!impl) {
        return impl.diagnostic();
    }
    return Database(std::move(impl).value());
}

Result<Database> Database::open_memory(std::vector<std::uint8_t> bytes,
                                       const OpenOptions& options) {
    auto impl = Impl::open_memory(std::move(bytes), options);
    if (!impl) {
        return impl.diagnostic();
    }
    return Database(std::move(impl).value());
}

Database::Database(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Database::Database(Database&& other) noexcept = default;
Database& Database::operator=(Database&& other) noexcept = default;
Database::~Database() = default;

const DatabaseHeader& Database::header() const noexcept { return impl_->header(); }
const OpenOptions& Database::options() const noexcept { return impl_->options(); }
std::uint32_t Database::page_size() const noexcept { return impl_->page_size(); }
std::uint32_t Database::usable_size() const noexcept { return impl_->usable_size(); }
std::uint32_t Database::page_count() const noexcept { return impl_->page_count(); }
std::uint64_t Database::file_size() const noexcept { return impl_->file_size(); }
std::uint64_t Database::file_offset(std::uint32_t page, std::uint32_t in_page) const {
    return impl_->file_offset(page, in_page);
}

Result<PageRef> Database::page(std::uint32_t page_number) {
    return impl_->page(page_number);
}
Result<BtreePage> Database::btree_page(std::uint32_t page_number) {
    return impl_->btree_page(page_number);
}
Result<CellInfo> Database::cell(std::uint32_t page_number, std::uint16_t cell_index) {
    return impl_->cell(page_number, cell_index);
}
Result<CellInfo> Database::cell(const BtreePage& page, std::uint16_t cell_index) {
    return impl_->cell(page, cell_index);
}
Result<RecoveredPayload> Database::payload(const CellInfo& cell) {
    return impl_->payload(cell);
}
Result<RecoveredRecord> Database::record(const CellInfo& cell, const DecodeOptions& options) {
    return impl_->record(cell, options);
}
Result<ScanStats> Database::scan_pages(const PageVisitor& visitor) {
    return impl_->scan_pages(visitor);
}

std::uint64_t Database::cache_bytes() const noexcept { return impl_->cache_bytes(); }
std::uint64_t Database::peak_cache_bytes() const noexcept { return impl_->peak_cache_bytes(); }
std::uint64_t Database::cache_hits() const noexcept { return impl_->cache_hits(); }
std::uint64_t Database::cache_misses() const noexcept { return impl_->cache_misses(); }
std::uint64_t Database::cache_evictions() const noexcept { return impl_->cache_evictions(); }

} // namespace sqlite_recovery
