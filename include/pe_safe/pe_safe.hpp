// SPDX-License-Identifier: MIT
// pe_safe: read-only, adversarial PE/COFF (PE32 / PE32+) image parser.
//
// Design contract:
//  * The parser never owns a copy of the image bytes. Every string, byte
//    range and table view returned to the caller aliases the caller supplied
//    buffer. The buffer must stay alive and unmodified while the PeImage and
//    any views derived from it are used.
//  * No dynamic allocation is performed on the hot structural path beyond
//    the metadata vectors (sections, imports, exports, relocations, ...).
//  * Every multi-byte read is performed with std::memcpy through a bounded
//    cursor: no unaligned dereference, no read beyond the input buffer can
//    occur, regardless of how adversarial the input is.
//  * The parser assumes a little-endian host (every supported PE target is
//    little-endian). Hosts with a different endianness are rejected at
//    compile time.

#ifndef PE_SAFE_PE_SAFE_HPP
#define PE_SAFE_PE_SAFE_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "pe_safe requires a little-endian host"
#endif

namespace pe_safe {

// Every malformed or unsupported image maps to a single, deterministic code.
enum class ParseError : std::uint8_t {
    kOk = 0,
    kTruncated,            // a required field or table runs past end-of-file
    kBadDosSignature,      // missing "MZ"
    kBadPeOffset,          // e_lfanew points before DOS header or past EOF
    kPeOffsetOverlap,      // e_lfanew points back into the DOS header itself
    kBadPeSignature,       // missing "PE\\0\\0"
    kBadMachine,           // unknown / unsupported Machine value
    kNoSections,           // executable image without sections
    kBadOptionalMagic,     // neither 0x10b (PE32) nor 0x20b (PE32+)
    kOptionalHeaderShort,  // SizeOfOptionalHeader too small for magic
    kDataDirCountInvalid,  // NumberOfRvaAndSizes larger than 16 or truncated
    kBadAlignment,         // FileAlignment / SectionAlignment invalid
    kBadSizeOfHeaders,     // headers exceed file or are inconsistent
    kBadSizeOfImage,       // virtual image size inconsistent with sections
    kSectionTableTruncated,// section table does not fit in the file
    kBadSection,           // section field invalid (zero VA, overflow, ...)
    kSectionOverlap,       // two sections overlap virtually or on disk
    kUnmappedRva,          // RVA falls into a hole / outside every section
    kRangeNotContiguous,   // requested RVA range crosses a section boundary
    kImportTruncated,      // import descriptor / thunk / name table truncated
    kImportNameTruncated,  // hint/name or DLL string lacks NUL terminator
    kImportChainTooLong,   // more thunks/descriptors than bytes can encode
    kExportTruncated,     // export directory or one of its tables truncated
    kForwarderTruncated,   // forwarder RVA points to an unterminated string
    kForwarderCycle,       // intra-module forwarder chain loops
    kRelocTruncated,       // relocation block malformed or truncated
    kCertificateOverflow,  // WIN_CERTIFICATE range leaves the file
    kCertificateMisaligned,// certificate directory not 8-byte aligned
    kDirectoryUnmapped,    // a non-empty data directory is not mapped
    kUnsupported,          // well-formed construct the parser refuses
};

const char* to_string(ParseError error) noexcept;

enum class Machine : std::uint16_t {
    kUnknown  = 0x0000,
    kI386     = 0x014c,
    kAmd64    = 0x8664,
    kArm      = 0x01c0,
    kArm64    = 0xaa64,
    kRiscv32  = 0x5032,
    kRiscv64  = 0x5064,
    kRiscv128 = 0x5128,
};

enum class Magic : std::uint16_t {
    kPe32   = 0x010b,
    kPe32Plus = 0x020b,
};

constexpr std::uint32_t kImageDirectoryEntries = 16;

struct DataDirectory {
    std::uint32_t rva  = 0;
    std::uint32_t size = 0;

    [[nodiscard]] bool empty() const noexcept { return rva == 0 && size == 0; }
};

struct SectionInfo {
    std::string_view name;                 // zero-copy, max 8 chars
    std::uint32_t virtual_size = 0;        // raw VirtualSize field
    std::uint32_t virtual_address = 0;     // RVA
    std::uint32_t size_of_raw_data = 0;
    std::uint32_t pointer_to_raw_data = 0; // 0 == BSS / uninitialized
    std::uint32_t characteristics = 0;
};

struct ImportFunction {
    bool by_ordinal = false;
    std::uint16_t ordinal = 0;             // valid when by_ordinal
    std::uint16_t hint = 0;                // valid when !by_ordinal
    std::string_view name;                 // zero-copy; empty for ordinals
};

struct ImportDll {
    std::string_view name;                 // zero-copy NUL terminated
    std::vector<ImportFunction> functions;
};

struct ExportFunction {
    std::uint32_t ordinal = 0;             // biased ordinal (1 based)
    std::uint32_t rva = 0;                 // 0 for unallocated holes
    std::string_view name;                 // zero-copy; empty for ordinal only
    std::string_view forwarder;            // zero-copy; empty when not forwarded
    bool forwarded = false;
};

// Raw little-endian IMAGE_REL_BASED_* entries (2 bytes each) for a page.
struct RelocBlock {
    std::uint32_t page_rva = 0;
    std::span<const std::byte> entries;    // count = entries.size() / 2
};

// One WIN_CERTIFICATE entry of the security (Authenticode) directory. The
// security directory uses file offsets, never RVAs.
struct CertificateEntry {
    std::uint32_t length = 0;              // wCertificateLength
    std::uint16_t revision = 0;
    std::uint16_t certificate_type = 0;
    std::span<const std::byte> data;       // zero-copy payload
};

// Byte ranges that must be excluded when computing the Authenticode image
// hash. Every span aliases the original input buffer and is ordered by file
// offset; empty spans are omitted.
struct AuthenticodeInfo {
    std::span<const std::byte> checksum_field;      // 4 bytes
    std::span<const std::byte> security_entry;      // 8 bytes in data dir
    std::span<const std::byte> certificate_table;   // whole WIN_CERT area
    std::vector<std::span<const std::byte>> hash_parts;
};

// Fully parsed, read-only view over an image. Construct through parse().
class PeImage {
public:
    PeImage() = default;
    ~PeImage();
    PeImage(const PeImage&) = delete;
    PeImage& operator=(const PeImage&) = delete;
    PeImage(PeImage&&) noexcept;
    PeImage& operator=(PeImage&&) noexcept;

    // ---- DOS ----
    [[nodiscard]] std::uint32_t e_lfanew() const noexcept;

    // ---- COFF file header ----
    [[nodiscard]] Machine machine() const noexcept;
    [[nodiscard]] std::uint16_t section_count() const noexcept;
    [[nodiscard]] std::uint32_t time_date_stamp() const noexcept;
    [[nodiscard]] std::uint32_t characteristics() const noexcept;

    // ---- Optional header ----
    [[nodiscard]] Magic magic() const noexcept;
    [[nodiscard]] bool is_pe32_plus() const noexcept;
    [[nodiscard]] std::uint64_t image_base() const noexcept;
    [[nodiscard]] std::uint32_t entry_point_rva() const noexcept;
    [[nodiscard]] std::uint32_t section_alignment() const noexcept;
    [[nodiscard]] std::uint32_t file_alignment() const noexcept;
    [[nodiscard]] std::uint32_t size_of_image() const noexcept;
    [[nodiscard]] std::uint32_t size_of_headers() const noexcept;
    [[nodiscard]] std::uint16_t subsystem() const noexcept;
    [[nodiscard]] std::uint16_t dll_characteristics() const noexcept;
    [[nodiscard]] std::uint32_t checksum() const noexcept;
    [[nodiscard]] const DataDirectory& data_directory(std::size_t index) const;

    // ---- Sections ----
    [[nodiscard]] std::span<const SectionInfo> sections() const noexcept;

    // ---- RVA translation ----
    // Returns the file offset of rva, or npos when the RVA lands in an
    // unmapped hole (headers are mapped for [0, SizeOfHeaders)).
    [[nodiscard]] std::size_t rva_to_offset(std::uint32_t rva) const noexcept;
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    // Bounded, zero-copy view of [rva, rva+size). Rejects ranges that are
    // unmapped, overflow, or straddle a section / header boundary.
    [[nodiscard]] bool rva_bytes(std::uint32_t rva, std::uint32_t size,
                                 std::span<const std::byte>& out) const noexcept;

    // ---- Directories ----
    [[nodiscard]] std::span<const ImportDll> imports() const noexcept;
    [[nodiscard]] std::span<const ExportFunction> exports() const noexcept;
    [[nodiscard]] const std::string_view& export_dll_name() const noexcept;
    [[nodiscard]] std::span<const RelocBlock> relocations() const noexcept;
    [[nodiscard]] std::span<const CertificateEntry> certificates() const noexcept;
    [[nodiscard]] const AuthenticodeInfo& authenticode() const noexcept;

    // Decode one raw relocation entry (unaligned-safe).
    [[nodiscard]] static std::uint8_t reloc_type(std::uint16_t entry) noexcept;
    [[nodiscard]] static std::uint16_t reloc_offset(std::uint16_t entry) noexcept;

    // Whole-image view handed to parse(); retained for zero-copy sub-views.
    [[nodiscard]] std::span<const std::byte> raw() const noexcept;

    // Implementation class. Defined in pe_safe.cpp.
    class Impl;

private:
    explicit PeImage(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
    friend ParseError parse(std::span<const std::byte>, std::unique_ptr<PeImage>&) noexcept;
};

// Parse a complete PE image. On success *out holds the PeImage and
// ParseError::kOk is returned; otherwise *out is reset and a specific error
// code is returned. Never throws, never reads outside `image`.
ParseError parse(std::span<const std::byte> image,
                 std::unique_ptr<PeImage>& out) noexcept;

// Convenience overload for raw byte buffers.
ParseError parse(const void* data, std::size_t size,
                 std::unique_ptr<PeImage>& out) noexcept;

} // namespace pe_safe

#endif // PE_SAFE_PE_SAFE_HPP
