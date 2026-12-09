#include "redolog/redolog.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <utility>
#include <vector>

namespace redolog {

namespace {

// Largest catalog the parser will buffer.  At 8 bytes per entry this covers
// more than one million extents (a 2 TiB virtual disk) while keeping the
// working set well below the 16 MiB allowance.
constexpr std::size_t kMaxCatalogBytes = 8u * 1024u * 1024u;

// Header field offsets (little endian), after the 8-byte "EDOLOG\0\0" magic.
enum HeaderOffset : unsigned {
    kOffMagic = 0,
    kOffVersion = 8,
    kOffCapacity = 16,    // total virtual sectors
    kOffCatalogSize = 24, // catalog size in bytes
    kOffBitmapSize = 32,  // bitmap size in sectors
    kOffExtentSize = 40,  // sectors per extent
    kOffGrain = 48,       // sectors per grain
    kOffNumExtents = 64,
    kOffHeaderSectors = 72,
};

std::uint32_t load32(const std::uint8_t* p) noexcept {
    std::uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::uint64_t load64(const std::uint8_t* p) noexcept {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

bool mul_overflow(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) {
        return true;
    }
    out = a * b;
    return false;
}

bool add_overflow(std::uint64_t a, std::uint64_t b, std::uint64_t& out) noexcept {
    if (b > std::numeric_limits<std::uint64_t>::max() - a) {
        return true;
    }
    out = a + b;
    return false;
}

std::uint64_t ceil_div(std::uint64_t a, std::uint64_t b) noexcept {
    return a == 0 ? 0 : (a - 1) / b + 1;
}

std::uint64_t round_up(std::uint64_t a, std::uint64_t m) noexcept {
    return m * ceil_div(a, m);
}

// Thread-safe full read: never mutates the descriptor's file offset, so many
// threads may call it on the same fd concurrently.  A short read at EOF is an
// error rather than a silent partial result.
bool pread_full(int fd, void* dst, std::size_t len, std::uint64_t offset) noexcept {
    auto* out = static_cast<std::uint8_t*>(dst);
    std::size_t done = 0;
    while (done < len) {
        std::uint64_t abs_off = 0;
        if (add_overflow(offset, done, abs_off) ||
            abs_off > static_cast<std::uint64_t>(
                          std::numeric_limits<off_t>::max())) {
            return false;
        }
        ssize_t n = ::pread(fd, out + done, len - done,
                            static_cast<off_t>(abs_off));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false; // unexpected EOF
        }
        done += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

const char* error_message(Error e) noexcept {
    switch (e) {
    case Error::None: return "success";
    case Error::IoError: return "read I/O failure";
    case Error::TruncatedHeader: return "file too small for redolog header";
    case Error::BadMagic: return "bad redolog magic";
    case Error::UnsupportedVersion: return "unsupported redolog version";
    case Error::UnsupportedHeaderSize: return "unsupported header size";
    case Error::UnsupportedGrain: return "unsupported grain geometry";
    case Error::UnsupportedExtentSize: return "unsupported extent geometry";
    case Error::GeometryOverflow: return "geometry multiplication overflow";
    case Error::GeometryMismatch: return "catalog/bitmap/header geometry conflict";
    case Error::TruncatedImage: return "file truncated behind declared geometry";
    case Error::CatalogOutOfRange: return "catalog extent outside data region/file";
    case Error::CatalogAlias: return "two catalog entries map the same extent";
    case Error::OutOfRange: return "request outside virtual capacity";
    case Error::BadArgument: return "invalid argument";
    case Error::NoMemory: return "working memory limit exceeded";
    }
    return "unknown error";
}

struct Image::Impl {
    int fd = -1;
    bool owns_fd = false;
    ImageInfo info{};

    static constexpr std::uint64_t catalog_start() noexcept { return kHeaderBytes; }

    std::uint64_t bitmap_start_sector() const noexcept {
        return kHeaderBytes / kSectorBytes + info.catalog_bytes / kSectorBytes;
    }

    void close() noexcept {
        if (fd >= 0 && owns_fd) {
            ::close(fd);
        }
        fd = -1;
        owns_fd = false;
    }

    Error read_catalog_entry(std::uint64_t extent_index,
                             std::uint64_t& sector_offset) const noexcept {
        std::uint64_t scaled = 0;
        std::uint64_t entry_off = 0;
        std::uint64_t region_end = 0;
        std::uint64_t entry_end = 0;
        if (mul_overflow(extent_index, sizeof(std::uint64_t), scaled) ||
            add_overflow(catalog_start(), scaled, entry_off) ||
            add_overflow(entry_off, sizeof(std::uint64_t), entry_end) ||
            add_overflow(catalog_start(), info.catalog_bytes, region_end) ||
            entry_end > region_end) {
            return Error::OutOfRange;
        }
        std::uint8_t buf[8];
        if (!pread_full(fd, buf, sizeof(buf), entry_off)) {
            return Error::IoError;
        }
        sector_offset = load64(buf);
        return Error::None;
    }

    std::uint64_t bitmap_sector_index(std::uint64_t extent_index) const noexcept {
        // Bitmap blocks are laid out contiguously: block e/512 starts at sector
        // (e/512)*512 and extent e occupies sub-slot e%512, which simplifies to
        // bitmap sector index e.
        return extent_index;
    }

    Error load_bitmap_sector(std::uint64_t extent_index,
                             std::uint8_t* sbuf) const noexcept {
        const std::uint64_t byte_off =
            (bitmap_start_sector() + bitmap_sector_index(extent_index)) *
            kSectorBytes;
        if (!pread_full(fd, sbuf, kSectorBytes, byte_off)) {
            return Error::IoError;
        }
        return Error::None;
    }
};

Image::Image() noexcept : impl_(nullptr) {}

Image::Image(Impl* impl) noexcept : impl_(impl) {}

Image::~Image() {
    if (impl_) {
        impl_->close();
        delete impl_;
    }
}

Image::Image(Image&& other) noexcept : impl_(other.impl_) {
    other.impl_ = nullptr;
}

Image& Image::operator=(Image&& other) noexcept {
    if (this != &other) {
        if (impl_) {
            impl_->close();
            delete impl_;
        }
        impl_ = other.impl_;
        other.impl_ = nullptr;
    }
    return *this;
}

bool Image::is_open() const noexcept { return impl_ && impl_->fd >= 0; }

void Image::close() noexcept {
    if (impl_) {
        impl_->close();
    }
}

const ImageInfo& Image::info() const noexcept {
    static const ImageInfo empty{};
    return impl_ ? impl_->info : empty;
}

Error Image::validate(Impl& st) {
    std::uint8_t hdr[kHeaderBytes];
    if (!pread_full(st.fd, hdr, kHeaderBytes, 0)) {
        // Distinguish a file smaller than the header from a genuine I/O fault.
        struct stat probe;
        if (::fstat(st.fd, &probe) == 0 &&
            static_cast<std::uint64_t>(probe.st_size) < kHeaderBytes) {
            return Error::TruncatedHeader;
        }
        return Error::IoError;
    }

    if (load64(hdr + kOffMagic) != kMagic64) {
        return Error::BadMagic;
    }
    if (load32(hdr + kOffVersion) != kVersion) {
        return Error::UnsupportedVersion;
    }
    if (load32(hdr + kOffHeaderSectors) != kHeaderBytes / kSectorBytes) {
        return Error::UnsupportedHeaderSize;
    }
    if (load32(hdr + kOffGrain) != kGrain) {
        return Error::UnsupportedGrain;
    }
    if (load32(hdr + kOffExtentSize) != kExtentSectors) {
        return Error::UnsupportedExtentSize;
    }

    const std::uint64_t capacity_sectors = load64(hdr + kOffCapacity);
    const std::uint64_t catalog_bytes = load64(hdr + kOffCatalogSize);
    const std::uint64_t bitmap_sectors = load64(hdr + kOffBitmapSize);
    const std::uint64_t hdr_num_extents = load32(hdr + kOffNumExtents);

    if (capacity_sectors == 0 || hdr_num_extents == 0 || catalog_bytes == 0) {
        return Error::GeometryMismatch;
    }

    // Header geometry must be internally consistent.
    const std::uint64_t want_extents = ceil_div(capacity_sectors, kExtentSectors);
    if (hdr_num_extents != want_extents) {
        return Error::GeometryMismatch;
    }
    std::uint64_t want_catalog_bytes = 0;
    if (mul_overflow(want_extents, sizeof(std::uint64_t), want_catalog_bytes)) {
        return Error::GeometryOverflow;
    }
    // The catalog region is padded out to a whole number of sectors; only the
    // first num_extents entries carry meaning.
    const std::uint64_t want_catalog_region = round_up(want_catalog_bytes, kSectorBytes);
    if (catalog_bytes != want_catalog_region || catalog_bytes % kSectorBytes != 0) {
        return Error::GeometryMismatch;
    }

    const std::uint64_t exact_bitmap_sectors = want_extents;
    const std::uint64_t want_bitmap_sectors =
        round_up(exact_bitmap_sectors, kBitmapBlockExtents);
    if (bitmap_sectors != exact_bitmap_sectors &&
        bitmap_sectors != want_bitmap_sectors) {
        return Error::GeometryMismatch;
    }

    // Layout: header | catalog | bitmap | data.  Every addition and
    // multiplication is checked for 64-bit wrap-around.
    std::uint64_t bitmap_bytes = 0;
    if (mul_overflow(bitmap_sectors, kSectorBytes, bitmap_bytes)) {
        return Error::GeometryOverflow;
    }
    std::uint64_t after_catalog = 0;
    if (add_overflow(kHeaderBytes, catalog_bytes, after_catalog)) {
        return Error::GeometryOverflow;
    }
    std::uint64_t data_start_bytes = 0;
    if (add_overflow(after_catalog, bitmap_bytes, data_start_bytes)) {
        return Error::GeometryOverflow;
    }
    // data_start_bytes is sector aligned by construction: the header, catalog
    // region and bitmap are all multiples of 512 bytes.
    const std::uint64_t data_start_sector = data_start_bytes / kSectorBytes;

    std::uint64_t capacity_bytes = 0;
    if (mul_overflow(capacity_sectors, kSectorBytes, capacity_bytes)) {
        return Error::GeometryOverflow;
    }

    struct stat sb;
    if (::fstat(st.fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        return Error::IoError;
    }
    const std::uint64_t file_bytes = static_cast<std::uint64_t>(sb.st_size);
    if (file_bytes < data_start_bytes) {
        return Error::TruncatedImage;
    }
    // Working-memory budget: the whole catalog is buffered (capped) and the
    // alias check needs a parallel 64-bit slot vector, so both must fit inside
    // the 16 MiB allowance with room to spare.
    if (catalog_bytes > kMaxCatalogBytes) {
        return Error::NoMemory;
    }
    const std::size_t num_entries =
        static_cast<std::size_t>(catalog_bytes / sizeof(std::uint64_t));

    struct Claim {
        std::uint64_t start; // sector relative to data region start
        std::uint64_t end;   // exclusive, in sectors
    };
    std::vector<std::uint64_t> catalog;
    std::vector<Claim> claims;
    try {
        catalog.resize(num_entries);
    } catch (const std::bad_alloc&) {
        return Error::NoMemory;
    }
    if (!pread_full(st.fd, catalog.data(), catalog_bytes,
                    Image::Impl::catalog_start())) {
        return Error::IoError;
    }

    std::uint64_t allocated_extents = 0;
    for (std::uint64_t entry_sector : catalog) {
        if (entry_sector == 0) {
            continue; // unallocated extent: reads back as zero
        }
        ++allocated_extents;

        if (entry_sector < data_start_sector) {
            return Error::CatalogOutOfRange;
        }
        // entry_sector is already a sector index and therefore always
        // 512-byte aligned; no finer alignment is mandated by the format.
        std::uint64_t entry_bytes = 0;
        std::uint64_t extent_end_bytes = 0;
        if (mul_overflow(entry_sector, kSectorBytes, entry_bytes) ||
            entry_bytes < data_start_bytes ||
            add_overflow(entry_bytes, kExtentBytes, extent_end_bytes) ||
            extent_end_bytes > file_bytes) {
            return Error::CatalogOutOfRange;
        }
        try {
            // Each entry claims kExtentSectors consecutive sectors inside the
            // data region.  Any overlap (including identical offsets) is an
            // illegal alias.
            claims.push_back(
                {entry_sector - data_start_sector,
                 entry_sector - data_start_sector + kExtentSectors});
        } catch (const std::bad_alloc&) {
            return Error::NoMemory;
        }
    }

    std::sort(claims.begin(), claims.end(),
              [](const Claim& a, const Claim& b) { return a.start < b.start; });
    for (std::size_t i = 1; i < claims.size(); ++i) {
        if (claims[i].start < claims[i - 1].end) {
            return Error::CatalogAlias;
        }
    }

    st.info.capacity_bytes = capacity_bytes;
    st.info.num_extents = want_extents;
    st.info.catalog_bytes = catalog_bytes;
    st.info.bitmap_sectors = bitmap_sectors;
    st.info.bitmap_bytes = bitmap_bytes;
    st.info.data_start_sector = data_start_sector;
    st.info.file_bytes = file_bytes;
    st.info.allocated_extents = allocated_extents;
    return Error::None;
}

Image Image::open_fd(int fd, Error* err) {
    auto set_err = [err](Error e) {
        if (err) {
            *err = e;
        }
        return e;
    };
    if (fd < 0) {
        set_err(Error::BadArgument);
        return Image{};
    }
    Impl* st = new (std::nothrow) Impl();
    if (!st) {
        set_err(Error::NoMemory);
        return Image{};
    }
    st->fd = fd;
    st->owns_fd = false;
    const Error e = validate(*st);
    if (e != Error::None) {
        delete st;
        set_err(e);
        return Image{};
    }
    if (err) {
        *err = Error::None;
    }
    return Image(st);
}

Image Image::open_path(const std::string& path, Error* err) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err) {
            *err = Error::IoError;
        }
        return Image{};
    }
    Image img = open_fd(fd, err);
    if (img.is_open()) {
        img.impl_->owns_fd = true;
    } else {
        ::close(fd);
    }
    return img;
}

Error Image::sector_allocated(std::uint64_t sector, bool& allocated) const {
    if (!impl_) {
        return Error::BadArgument;
    }
    const std::uint64_t capacity_sectors = impl_->info.capacity_bytes / kSectorBytes;
    if (sector >= capacity_sectors) {
        return Error::OutOfRange;
    }
    const std::uint64_t ext = sector / kExtentSectors;
    std::uint64_t entry = 0;
    Error e = impl_->read_catalog_entry(ext, entry);
    if (e != Error::None) {
        return e;
    }
    if (entry == 0) {
        allocated = false;
        return Error::None;
    }
    std::uint8_t bmp[kSectorBytes];
    e = impl_->load_bitmap_sector(ext, bmp);
    if (e != Error::None) {
        return e;
    }
    const std::uint32_t bit_index =
        static_cast<std::uint32_t>(sector % kExtentSectors);
    allocated = (bmp[bit_index >> 3] &
                 (std::uint8_t{1} << (bit_index & 7u))) != 0;
    return Error::None;
}

Error Image::read(std::uint64_t byte_offset, void* dst,
                  std::size_t byte_count) const {
    if (!impl_) {
        return Error::BadArgument;
    }
    if (byte_count == 0) {
        return Error::None;
    }
    if (dst == nullptr) {
        return Error::BadArgument;
    }
    std::uint64_t end = 0;
    if (add_overflow(byte_offset, byte_count, end) ||
        end > impl_->info.capacity_bytes) {
        return Error::OutOfRange;
    }

    auto* out = static_cast<std::uint8_t*>(dst);
    const std::uint64_t first_sector = byte_offset / kSectorBytes;
    const std::uint64_t end_sector = ceil_div(end, kSectorBytes);

    std::uint64_t sector = first_sector;
    while (sector < end_sector) {
        const std::uint64_t ext = sector / kExtentSectors;
        std::uint64_t extent_end_sector = 0;
        if (add_overflow(ext, 1, extent_end_sector) ||
            mul_overflow(extent_end_sector, kExtentSectors, extent_end_sector)) {
            return Error::GeometryOverflow;
        }
        if (extent_end_sector > end_sector) {
            extent_end_sector = end_sector;
        }

        std::uint64_t entry = 0;
        Error e = impl_->read_catalog_entry(ext, entry);
        if (e != Error::None) {
            return e;
        }

        if (entry == 0) {
            // Unallocated extent: every covered virtual byte reads as zero.
            const std::uint64_t cstart =
                std::max(sector * kSectorBytes, byte_offset);
            const std::uint64_t cend =
                std::min(extent_end_sector * kSectorBytes, end);
            if (cend > cstart) {
                std::memset(out + (cstart - byte_offset), 0,
                            static_cast<std::size_t>(cend - cstart));
            }
            sector = extent_end_sector;
            continue;
        }

        std::uint8_t bmp[kSectorBytes];
        e = impl_->load_bitmap_sector(ext, bmp);
        if (e != Error::None) {
            return e;
        }

        std::uint32_t s = static_cast<std::uint32_t>(sector % kExtentSectors);
        while (sector < extent_end_sector) {
            const bool bit =
                (bmp[s >> 3] & (std::uint8_t{1} << (s & 7u))) != 0;
            std::uint32_t run = 1;
            while (sector + run < extent_end_sector) {
                const std::uint32_t nxt = s + run;
                const bool next_bit =
                    (bmp[nxt >> 3] & (std::uint8_t{1} << (nxt & 7u))) != 0;
                if (next_bit != bit) {
                    break;
                }
                ++run;
            }

            const std::uint64_t cstart =
                std::max(sector * kSectorBytes, byte_offset);
            const std::uint64_t cend =
                std::min((sector + run) * kSectorBytes, end);
            if (cend > cstart) {
                auto* target = out + (cstart - byte_offset);
                const std::size_t len = static_cast<std::size_t>(cend - cstart);
                if (!bit) {
                    std::memset(target, 0, len);
                } else {
                    std::uint64_t file_off = 0;
                    if (mul_overflow(entry, kSectorBytes, file_off)) {
                        return Error::GeometryOverflow;
                    }
                    file_off += static_cast<std::uint64_t>(s) * kSectorBytes;
                    file_off += cstart - sector * kSectorBytes;
                    if (!pread_full(impl_->fd, target, len, file_off)) {
                        return Error::IoError;
                    }
                }
            }
            sector += run;
            s += run;
        }
    }
    return Error::None;
}

} // namespace redolog
