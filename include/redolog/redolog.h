#ifndef REDOLOG_READER_H
#define REDOLOG_READER_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace redolog {

// On-disk constants of the Bochs Redolog ("redolog") incremental snapshot
// format.  All multi-byte fields are little endian.
inline constexpr std::size_t kHeaderBytes = 1024;
inline constexpr std::size_t kSectorBytes = 512;
inline constexpr std::uint64_t kMagic64 = 0x0000474f4c4f4445ull; // "EDOLOG\0\0"
inline constexpr std::uint32_t kVersion = 1;
inline constexpr std::uint32_t kGrain = 1;
inline constexpr std::uint32_t kExtentSectors = 4096; // 2 MiB per extent
inline constexpr std::uint32_t kExtentBytes = kExtentSectors * kSectorBytes;
inline constexpr std::uint32_t kBitmapBlockExtents = 512; // bitmap block = 256 KiB

// Hard upper bound on the scratch memory the parser is allowed to allocate.
inline constexpr std::size_t kMaxWorkingBytes = 16u * 1024u * 1024u;

enum class Error {
    None = 0,
    IoError,
    TruncatedHeader,
    BadMagic,
    UnsupportedVersion,
    UnsupportedHeaderSize,
    UnsupportedGrain,
    UnsupportedExtentSize,
    GeometryOverflow,
    GeometryMismatch,
    TruncatedImage,
    CatalogOutOfRange,
    CatalogAlias,
    OutOfRange,
    BadArgument,
    NoMemory,
};

const char* error_message(Error e) noexcept;

struct ImageInfo {
    std::uint64_t capacity_bytes = 0;   // virtual disk size
    std::uint64_t num_extents = 0;      // catalog entries
    std::uint64_t catalog_bytes = 0;
    std::uint64_t bitmap_sectors = 0;
    std::uint64_t bitmap_bytes = 0;
    std::uint64_t data_start_sector = 0;
    std::uint64_t file_bytes = 0;
    std::uint64_t allocated_extents = 0;
};

// Read-only, thread-safe view of a Bochs Redolog incremental snapshot.
//
// Every public method is safe to invoke concurrently from multiple threads on
// the same Image instance.  The constructor only stores the file descriptor;
// the potentially rejecting validation runs in open().
class Image {
public:
    Image() noexcept;
    ~Image();

    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    Image(Image&& other) noexcept;
    Image& operator=(Image&& other) noexcept;

    // Opens a path read-only (O_RDONLY | O_CLOEXEC) and fully validates the
    // image.  On failure the returned object is closed and *err (when given)
    // describes the rejection reason.
    static Image open_path(const std::string& path, Error* err = nullptr);

    // Wraps an already opened descriptor.  The descriptor must be seekable and
    // readable.  Ownership is transferred: close()/the destructor close it.
    static Image open_fd(int fd, Error* err = nullptr);

    bool is_open() const noexcept;
    void close() noexcept;

    const ImageInfo& info() const noexcept;

    // Reads exactly byte_count virtual bytes starting at byte_offset into dst
    // (dst must reference at least byte_count readable/writable bytes).
    // Sectors never written by the snapshot read back as zero.
    //
    // Returns Error::None on success.  Partial reads never occur: any I/O
    // failure aborts the whole call.
    Error read(std::uint64_t byte_offset, void* dst, std::size_t byte_count) const;

    // Reports whether the 512-byte sector at virtual sector index sector is
    // backed by a data block in the snapshot (false means it reads as zero).
    Error sector_allocated(std::uint64_t sector, bool& allocated) const;

private:
    struct Impl;
    explicit Image(Impl* impl) noexcept;
    static Error validate(Impl& st);
    Impl* impl_;
};

} // namespace redolog

#endif
