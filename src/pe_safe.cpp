// Implementation of the read-only adversarial PE/COFF parser.

#include "pe_safe/pe_safe.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <string>
#include <unordered_set>

namespace pe_safe {

namespace {

// On-disk structures. Packed so offsetof() yields the exact file layout; all
// access goes through memcpy(), never through a cast pointer.
#pragma pack(push, 1)
struct RawDosHeader {
    std::uint16_t e_magic;
    std::uint16_t e_cblp;
    std::uint16_t e_cp;
    std::uint16_t e_crlc;
    std::uint16_t e_cparhdr;
    std::uint16_t e_minalloc;
    std::uint16_t e_maxalloc;
    std::uint16_t e_ss;
    std::uint16_t e_sp;
    std::uint16_t e_csum;
    std::uint16_t e_ip;
    std::uint16_t e_cs;
    std::uint16_t e_lfarlc;
    std::uint16_t e_ovno;
    std::uint16_t e_res[4];
    std::uint16_t e_oemid;
    std::uint16_t e_oeminfo;
    std::uint16_t e_res2[10];
    std::uint32_t e_lfanew;
};

struct RawFileHeader {
    std::uint16_t machine;
    std::uint16_t number_of_sections;
    std::uint32_t time_date_stamp;
    std::uint32_t pointer_to_symbol_table;
    std::uint32_t number_of_symbols;
    std::uint16_t size_of_optional_header;
    std::uint16_t characteristics;
};

struct RawDataDirectory {
    std::uint32_t virtual_address;
    std::uint32_t size;
};

struct RawOptionalHeader32 {
    std::uint16_t magic;
    std::uint8_t  major_linker_version;
    std::uint8_t  minor_linker_version;
    std::uint32_t size_of_code;
    std::uint32_t size_of_initialized_data;
    std::uint32_t size_of_uninitialized_data;
    std::uint32_t address_of_entry_point;
    std::uint32_t base_of_code;
    std::uint32_t base_of_data;
    std::uint32_t image_base;
    std::uint32_t section_alignment;
    std::uint32_t file_alignment;
    std::uint16_t major_operating_system_version;
    std::uint16_t minor_operating_system_version;
    std::uint16_t major_image_version;
    std::uint16_t minor_image_version;
    std::uint16_t major_subsystem_version;
    std::uint16_t minor_subsystem_version;
    std::uint32_t win32_version_value;
    std::uint32_t size_of_image;
    std::uint32_t size_of_headers;
    std::uint32_t check_sum;
    std::uint16_t subsystem;
    std::uint16_t dll_characteristics;
    std::uint32_t size_of_stack_reserve;
    std::uint32_t size_of_stack_commit;
    std::uint32_t size_of_heap_reserve;
    std::uint32_t size_of_heap_commit;
    std::uint32_t loader_flags;
    std::uint32_t number_of_rva_and_sizes;
};

struct RawOptionalHeader64 {
    std::uint16_t magic;
    std::uint8_t  major_linker_version;
    std::uint8_t  minor_linker_version;
    std::uint32_t size_of_code;
    std::uint32_t size_of_initialized_data;
    std::uint32_t size_of_uninitialized_data;
    std::uint32_t address_of_entry_point;
    std::uint32_t base_of_code;
    std::uint64_t image_base;
    std::uint32_t section_alignment;
    std::uint32_t file_alignment;
    std::uint16_t major_operating_system_version;
    std::uint16_t minor_operating_system_version;
    std::uint16_t major_image_version;
    std::uint16_t minor_image_version;
    std::uint16_t major_subsystem_version;
    std::uint16_t minor_subsystem_version;
    std::uint32_t win32_version_value;
    std::uint32_t size_of_image;
    std::uint32_t size_of_headers;
    std::uint32_t check_sum;
    std::uint16_t subsystem;
    std::uint16_t dll_characteristics;
    std::uint64_t size_of_stack_reserve;
    std::uint64_t size_of_stack_commit;
    std::uint64_t size_of_heap_reserve;
    std::uint64_t size_of_heap_commit;
    std::uint32_t loader_flags;
    std::uint32_t number_of_rva_and_sizes;
};

struct RawSectionHeader {
    std::uint8_t  name[8];
    std::uint32_t virtual_size;
    std::uint32_t virtual_address;
    std::uint32_t size_of_raw_data;
    std::uint32_t pointer_to_raw_data;
    std::uint32_t pointer_to_relocations;
    std::uint32_t pointer_to_linenumbers;
    std::uint16_t number_of_relocations;
    std::uint16_t number_of_linenumbers;
    std::uint32_t characteristics;
};

struct RawImportDescriptor {
    std::uint32_t original_first_thunk;
    std::uint32_t time_date_stamp;
    std::uint32_t forwarder_chain;
    std::uint32_t name;
    std::uint32_t first_thunk;
};

struct RawExportDirectory {
    std::uint32_t characteristics;
    std::uint32_t time_date_stamp;
    std::uint16_t major_version;
    std::uint16_t minor_version;
    std::uint32_t name;
    std::uint32_t base;
    std::uint32_t number_of_functions;
    std::uint32_t number_of_names;
    std::uint32_t address_of_functions;
    std::uint32_t address_of_names;
    std::uint32_t address_of_name_ordinals;
};

struct RawBaseRelocation {
    std::uint32_t virtual_address;
    std::uint32_t size_of_block;
};

struct RawWinCertificate {
    std::uint32_t length;
    std::uint16_t revision;
    std::uint16_t certificate_type;
};
#pragma pack(pop)

static_assert(sizeof(RawDosHeader) == 64);
static_assert(offsetof(RawDosHeader, e_lfanew) == 0x3c);
static_assert(sizeof(RawFileHeader) == 20);
static_assert(sizeof(RawDataDirectory) == 8);
static_assert(sizeof(RawOptionalHeader32) == 96);
static_assert(sizeof(RawOptionalHeader64) == 112);
static_assert(offsetof(RawOptionalHeader32, check_sum) == 64);
static_assert(offsetof(RawOptionalHeader64, check_sum) == 64);
static_assert(offsetof(RawOptionalHeader32, number_of_rva_and_sizes) == 92);
static_assert(offsetof(RawOptionalHeader64, number_of_rva_and_sizes) == 108);
static_assert(sizeof(RawSectionHeader) == 40);
static_assert(sizeof(RawImportDescriptor) == 20);
static_assert(sizeof(RawExportDirectory) == 40);
static_assert(sizeof(RawBaseRelocation) == 8);
static_assert(sizeof(RawWinCertificate) == 8);

constexpr std::uint16_t kDosMagic = 0x5A4D;       // "MZ"
constexpr std::uint32_t kPeMagic = 0x00004550;   // "PE\0\0"
constexpr std::uint16_t kOptMagic32 = 0x010b;
constexpr std::uint16_t kOptMagic64 = 0x020b;
constexpr std::uint16_t kFileExecutableImage = 0x0002;
constexpr std::uint32_t kOrdinalFlag32 = 0x80000000u;
constexpr std::uint64_t kOrdinalFlag64 = 0x8000000000000000ull;
constexpr std::size_t kMaxSections = 4096;
constexpr std::size_t kMaxNameLength = 1u << 16;
constexpr std::size_t kMaxForwarderDepth = 256;

bool is_power_of_two(std::uint64_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
}

bool sum_fits_u32(std::uint32_t a, std::uint32_t b) noexcept {
    return static_cast<std::uint64_t>(a) + static_cast<std::uint64_t>(b)
           <= 0xffffffffull;
}

// Bounded cursor over the immutable input buffer. Every read is length
// checked and uses memcpy, so alignment and OOB accesses are impossible.
class Cursor {
public:
    Cursor(const std::uint8_t* data, std::size_t size) noexcept
        : data_(data), size_(size), pos_(0) {}

    bool seek(std::size_t pos) noexcept {
        if (pos > size_) return false;
        pos_ = pos;
        return true;
    }

    bool advance(std::size_t bytes) noexcept {
        if (bytes > size_ - pos_) return false;
        pos_ += bytes;
        return true;
    }

    bool can_read(std::size_t bytes) const noexcept {
        return bytes <= size_ - pos_;
    }

    bool range_valid(std::size_t offset, std::size_t bytes) const noexcept {
        return offset <= size_ && bytes <= size_ - offset;
    }

    template <typename T>
    bool read(T& out) noexcept {
        if (!can_read(sizeof(T))) return false;
        std::memcpy(&out, data_ + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }

    template <typename T>
    bool read_at(std::size_t offset, T& out) noexcept {
        if (!range_valid(offset, sizeof(T))) return false;
        std::memcpy(&out, data_ + offset, sizeof(T));
        return true;
    }

    const std::uint8_t* ptr(std::size_t offset) const noexcept {
        return data_ + offset;
    }
    std::size_t size() const noexcept { return size_; }
    std::size_t pos() const noexcept { return pos_; }

    std::span<const std::byte> bytes(std::size_t offset,
                                     std::size_t bytes_count) const noexcept {
        if (!range_valid(offset, bytes_count)) return {};
        return {reinterpret_cast<const std::byte*>(data_ + offset), bytes_count};
    }

private:
    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t pos_;
};

// A file-backed, contiguous VA region (header identity mapping or one
// section's initialized payload). BSS tails are intentionally absent.
struct MappedRegion {
    std::uint32_t rva = 0;
    std::uint32_t size = 0;
    std::size_t file_offset = 0;
};

} // namespace

// ---------------------------------------------------------------------------
// PeImage::Impl holds all parsed metadata. Views alias the caller buffer.
// ---------------------------------------------------------------------------
class PeImage::Impl {
public:
    const std::uint8_t* data = nullptr;
    std::size_t file_size = 0;

    std::uint32_t dos_lfanew = 0;
    Machine machine = Machine::kUnknown;
    std::uint16_t coff_section_count = 0;
    std::uint32_t time_date_stamp = 0;
    std::uint32_t coff_characteristics = 0;
    Magic magic = Magic::kPe32;
    bool pe32_plus = false;
    std::uint64_t image_base = 0;
    std::uint32_t entry_point = 0;
    std::uint32_t section_alignment = 0;
    std::uint32_t file_alignment = 0;
    std::uint32_t size_of_image = 0;
    std::uint32_t size_of_headers = 0;
    std::uint16_t subsystem = 0;
    std::uint16_t dll_characteristics = 0;
    std::uint32_t check_sum = 0;
    std::array<DataDirectory, kImageDirectoryEntries> directories{};

    std::vector<SectionInfo> sections;
    std::vector<MappedRegion> regions;
    std::vector<ImportDll> imports;
    std::vector<ExportFunction> exports;
    std::string_view export_dll_name;
    std::vector<RelocBlock> relocations;
    std::vector<CertificateEntry> certificates;
    AuthenticodeInfo authenticode{};

    const MappedRegion* region_for_rva(std::uint32_t rva) const noexcept {
        for (const MappedRegion& region : regions) {
            if (rva >= region.rva && rva - region.rva < region.size) {
                return &region;
            }
        }
        return nullptr;
    }

    std::size_t rva_to_offset(std::uint32_t rva) const noexcept {
        const MappedRegion* region = region_for_rva(rva);
        if (!region) return PeImage::npos;
        return region->file_offset + (rva - region->rva);
    }

    bool rva_range(std::uint32_t rva, std::uint32_t length,
                   std::span<const std::byte>& out) const noexcept {
        if (length == 0) {
            out = {};
            return true;
        }
        const MappedRegion* region = region_for_rva(rva);
        if (!region) return false;
        if (static_cast<std::uint64_t>(rva) + length >
            static_cast<std::uint64_t>(region->rva) + region->size) {
            return false; // range straddles a mapping boundary / hole
        }
        std::size_t offset = region->file_offset + (rva - region->rva);
        out = {reinterpret_cast<const std::byte*>(data + offset), length};
        return true;
    }

    // NUL-terminated string at an RVA; rejects unterminated / oversized names.
    ParseError rva_cstring(std::uint32_t rva, std::string_view& out) const {
        const MappedRegion* region = region_for_rva(rva);
        if (!region) return ParseError::kUnmappedRva;
        std::size_t offset = region->file_offset + (rva - region->rva);
        std::size_t remain = file_size - offset;
        const std::uint8_t* begin = data + offset;
        std::size_t length = 0;
        while (length < remain && begin[length] != 0) {
            ++length;
            if (length > kMaxNameLength) return ParseError::kImportNameTruncated;
        }
        if (length == remain) return ParseError::kImportNameTruncated;
        out = {reinterpret_cast<const char*>(begin), length};
        return ParseError::kOk;
    }
};

namespace {

bool known_machine(std::uint16_t value) noexcept {
    switch (value) {
    case 0x014c: // I386
    case 0x8664: // AMD64
    case 0x01c0: // ARM
    case 0xaa64: // ARM64
    case 0x5032: // RISCV32
    case 0x5064: // RISCV64
    case 0x5128: // RISCV128
        return true;
    default:
        return false;
    }
}

class Parser {
public:
    Parser(const std::uint8_t* data, std::size_t size) noexcept
        : cur_(data, size), size_(size) {
        impl_ = std::make_unique<PeImage::Impl>();
        impl_->data = data;
        impl_->file_size = size;
    }

    ParseError run() noexcept {
        ParseError error = parse_dos_and_coff();
        if (error != ParseError::kOk) return error;
        error = parse_sections();
        if (error != ParseError::kOk) return error;
        error = parse_directories();
        if (error != ParseError::kOk) return error;
        error = build_authenticode();
        if (error != ParseError::kOk) return error;
        return ParseError::kOk;
    }

    std::unique_ptr<PeImage::Impl> take() noexcept { return std::move(impl_); }

private:
    Cursor cur_;
    std::size_t size_;
    std::unique_ptr<PeImage::Impl> impl_;

    std::size_t pe_offset_ = 0;
    std::size_t opt_header_offset_ = 0;
    std::size_t opt_header_size_ = 0;
    std::size_t section_table_offset_ = 0;
    std::size_t data_dir_offset_ = 0;
    std::uint32_t data_dir_count_ = 0;

    ParseError parse_dos_and_coff() noexcept {
        if (size_ < sizeof(RawDosHeader)) return ParseError::kTruncated;

        RawDosHeader dos{};
        if (!cur_.read_at(0, dos)) return ParseError::kTruncated;
        if (dos.e_magic != kDosMagic) return ParseError::kBadDosSignature;

        // e_lfanew must leave the DOS header entirely and fit the file.
        if (dos.e_lfanew < sizeof(RawDosHeader))
            return ParseError::kPeOffsetOverlap;
        if (static_cast<std::uint64_t>(dos.e_lfanew) + 4 > size_)
            return ParseError::kBadPeOffset;
        pe_offset_ = dos.e_lfanew;
        impl_->dos_lfanew = dos.e_lfanew;

        std::uint32_t signature = 0;
        if (!cur_.read_at(pe_offset_, signature))
            return ParseError::kTruncated;
        if (signature != kPeMagic) return ParseError::kBadPeSignature;

        std::size_t coff_offset = pe_offset_ + 4;
        RawFileHeader coff{};
        if (!cur_.read_at(coff_offset, coff))
            return ParseError::kTruncated;

        if (!known_machine(coff.machine))
            return ParseError::kBadMachine;
        impl_->machine = static_cast<Machine>(coff.machine);
        if (coff.number_of_sections == 0)
            return ParseError::kNoSections;
        if (coff.number_of_sections > kMaxSections)
            return ParseError::kBadSection;
        if ((coff.characteristics & kFileExecutableImage) == 0)
            return ParseError::kUnsupported; // object files are not images
        impl_->coff_section_count = coff.number_of_sections;
        impl_->time_date_stamp = coff.time_date_stamp;
        impl_->coff_characteristics = coff.characteristics;

        opt_header_offset_ = coff_offset + sizeof(RawFileHeader);
        opt_header_size_ = coff.size_of_optional_header;

        if (opt_header_size_ < sizeof(std::uint16_t) ||
            !cur_.range_valid(opt_header_offset_, opt_header_size_)) {
            return ParseError::kOptionalHeaderShort;
        }

        std::uint16_t magic = 0;
        if (!cur_.read_at(opt_header_offset_, magic))
            return ParseError::kTruncated;
        if (magic != kOptMagic32 && magic != kOptMagic64)
            return ParseError::kBadOptionalMagic;

        if (magic == kOptMagic32) {
            if (opt_header_size_ < sizeof(RawOptionalHeader32))
                return ParseError::kOptionalHeaderShort;
            impl_->pe32_plus = false;
            impl_->magic = Magic::kPe32;
        } else {
            if (opt_header_size_ < sizeof(RawOptionalHeader64))
                return ParseError::kOptionalHeaderShort;
            impl_->pe32_plus = true;
            impl_->magic = Magic::kPe32Plus;
        }

        // Optional header / machine consistency.
        if (magic == kOptMagic32 && coff.machine == 0x8664)
            return ParseError::kBadOptionalMagic;
        if (magic == kOptMagic64 && coff.machine == 0x014c)
            return ParseError::kBadOptionalMagic;

        ParseError error = read_optional_fields();
        if (error != ParseError::kOk) return error;

        section_table_offset_ = opt_header_offset_ + opt_header_size_;
        std::uint64_t table_bytes =
            static_cast<std::uint64_t>(coff.number_of_sections) *
            sizeof(RawSectionHeader);
        if (table_bytes > size_ ||
            section_table_offset_ + table_bytes > size_) {
            return ParseError::kSectionTableTruncated;
        }
        return ParseError::kOk;
    }

    ParseError read_optional_fields() noexcept {
        std::uint16_t magic = 0;
        cur_.read_at(opt_header_offset_, magic);

        std::uint32_t section_alignment = 0, file_alignment = 0;
        std::uint32_t size_of_image = 0, size_of_headers = 0;
        std::uint32_t check_sum = 0, number_of_rva = 0, entry = 0;
        std::uint16_t subsystem = 0, dll_characteristics = 0;
        std::uint64_t image_base = 0;

        if (magic == kOptMagic32) {
            RawOptionalHeader32 hdr{};
            if (!cur_.read_at(opt_header_offset_, hdr))
                return ParseError::kTruncated;
            section_alignment = hdr.section_alignment;
            file_alignment = hdr.file_alignment;
            size_of_image = hdr.size_of_image;
            size_of_headers = hdr.size_of_headers;
            check_sum = hdr.check_sum;
            number_of_rva = hdr.number_of_rva_and_sizes;
            entry = hdr.address_of_entry_point;
            subsystem = hdr.subsystem;
            dll_characteristics = hdr.dll_characteristics;
            image_base = hdr.image_base;
        } else {
            RawOptionalHeader64 hdr{};
            if (!cur_.read_at(opt_header_offset_, hdr))
                return ParseError::kTruncated;
            section_alignment = hdr.section_alignment;
            file_alignment = hdr.file_alignment;
            size_of_image = hdr.size_of_image;
            size_of_headers = hdr.size_of_headers;
            check_sum = hdr.check_sum;
            number_of_rva = hdr.number_of_rva_and_sizes;
            entry = hdr.address_of_entry_point;
            subsystem = hdr.subsystem;
            dll_characteristics = hdr.dll_characteristics;
            image_base = hdr.image_base;
        }

        if (!is_power_of_two(file_alignment) ||
            file_alignment < 512 || file_alignment > 0x10000) {
            return ParseError::kBadAlignment;
        }
        if (!is_power_of_two(section_alignment) ||
            section_alignment < file_alignment) {
            return ParseError::kBadAlignment;
        }
        if (size_of_headers % file_alignment != 0)
            return ParseError::kBadSizeOfHeaders;
        if (static_cast<std::uint64_t>(size_of_headers) > size_)
            return ParseError::kBadSizeOfHeaders;
        if (size_of_image % section_alignment != 0 || size_of_image == 0)
            return ParseError::kBadSizeOfImage;
        if (section_table_offset_ +
                static_cast<std::uint64_t>(impl_->coff_section_count) *
                    sizeof(RawSectionHeader) >
            size_of_headers) {
            return ParseError::kSectionTableTruncated;
        }
        if (number_of_rva > kImageDirectoryEntries)
            return ParseError::kDataDirCountInvalid;

        impl_->section_alignment = section_alignment;
        impl_->file_alignment = file_alignment;
        impl_->size_of_image = size_of_image;
        impl_->size_of_headers = size_of_headers;
        impl_->check_sum = check_sum;
        impl_->entry_point = entry;
        impl_->subsystem = subsystem;
        impl_->dll_characteristics = dll_characteristics;
        impl_->image_base = image_base;
        data_dir_count_ = number_of_rva;

        data_dir_offset_ = opt_header_offset_ +
                           (magic == kOptMagic32
                                ? sizeof(RawOptionalHeader32)
                                : sizeof(RawOptionalHeader64));
        std::uint64_t dir_bytes =
            static_cast<std::uint64_t>(number_of_rva) * sizeof(RawDataDirectory);
        if (data_dir_offset_ + dir_bytes >
            opt_header_offset_ + opt_header_size_) {
            return ParseError::kDataDirCountInvalid;
        }
        for (std::uint32_t i = 0; i < number_of_rva; ++i) {
            RawDataDirectory raw{};
            if (!cur_.read_at(data_dir_offset_ + i * sizeof(raw), raw))
                return ParseError::kTruncated;
            impl_->directories[i] = {raw.virtual_address, raw.size};
        }

        // Header bytes are identity mapped RVA [0, SizeOfHeaders).
        impl_->regions.push_back(
            MappedRegion{0, size_of_headers, 0});
        return ParseError::kOk;
    }

    ParseError parse_sections() noexcept {
        const std::uint16_t count = impl_->coff_section_count;
        impl_->sections.reserve(count);

        struct RawRange {
            std::uint32_t start;
            std::uint32_t end;
        };
        std::vector<RawRange> virtual_ranges;
        std::vector<RawRange> file_ranges;
        virtual_ranges.reserve(count);
        file_ranges.reserve(count);

        for (std::uint16_t i = 0; i < count; ++i) {
            std::size_t offset =
                section_table_offset_ + i * sizeof(RawSectionHeader);
            RawSectionHeader raw{};
            if (!cur_.read_at(offset, raw))
                return ParseError::kSectionTableTruncated;

            if (raw.virtual_address == 0)
                return ParseError::kBadSection;
            if (raw.virtual_address % impl_->section_alignment != 0)
                return ParseError::kBadSection;

            // VirtualSize == 0 is legal: the in-memory size then equals
            // SizeOfRawData.
            std::uint32_t effective_virtual =
                raw.virtual_size != 0 ? raw.virtual_size
                                      : raw.size_of_raw_data;
            if (effective_virtual == 0)
                return ParseError::kBadSection;
            if (!sum_fits_u32(raw.virtual_address, effective_virtual))
                return ParseError::kBadSection;
            std::uint32_t virtual_end =
                raw.virtual_address + effective_virtual;
            if (virtual_end > impl_->size_of_image)
                return ParseError::kBadSizeOfImage;

            bool has_raw_data = raw.size_of_raw_data != 0 ||
                                raw.pointer_to_raw_data != 0;
            if (has_raw_data) {
                if (raw.size_of_raw_data == 0 ||
                    raw.pointer_to_raw_data == 0) {
                    return ParseError::kBadSection;
                }
                if (raw.pointer_to_raw_data % impl_->file_alignment != 0)
                    return ParseError::kBadSection;
                if (!sum_fits_u32(raw.pointer_to_raw_data,
                                  raw.size_of_raw_data)) {
                    return ParseError::kBadSection;
                }
                std::uint32_t raw_end =
                    raw.pointer_to_raw_data + raw.size_of_raw_data;
                if (raw_end > size_)
                    return ParseError::kBadSection;
                if (raw.pointer_to_raw_data < impl_->size_of_headers)
                    return ParseError::kBadSection;
            } else {
                // Pure BSS: nothing file-backed, no mapped region.
            }

            // Section names are 8 byte fields, NUL padded (or exactly 8).
            std::size_t name_len = 0;
            while (name_len < 8 && raw.name[name_len] != 0) ++name_len;
            std::string_view section_name(
                reinterpret_cast<const char*>(
                    impl_->data + offset + offsetof(RawSectionHeader, name)),
                name_len);

            SectionInfo info;
            info.name = section_name;
            info.virtual_size = raw.virtual_size;
            info.virtual_address = raw.virtual_address;
            info.size_of_raw_data = raw.size_of_raw_data;
            info.pointer_to_raw_data = raw.pointer_to_raw_data;
            info.characteristics = raw.characteristics;
            impl_->sections.push_back(info);

            virtual_ranges.push_back({raw.virtual_address, virtual_end});
            if (has_raw_data) {
                file_ranges.push_back(
                    {raw.pointer_to_raw_data,
                     raw.pointer_to_raw_data + raw.size_of_raw_data});
                // Only the initialized, file-backed section bytes are
                // addressable; BSS tails stay unmapped.
                std::uint32_t mapped_virtual =
                    std::min(effective_virtual, raw.size_of_raw_data);
                impl_->regions.push_back(
                    MappedRegion{raw.virtual_address, mapped_virtual,
                                 raw.pointer_to_raw_data});
            }
        }

        auto overlaps = [](const std::vector<RawRange>& ranges) {
            for (std::size_t a = 0; a < ranges.size(); ++a) {
                for (std::size_t b = a + 1; b < ranges.size(); ++b) {
                    if (ranges[a].start < ranges[b].end &&
                        ranges[b].start < ranges[a].end) {
                        return true;
                    }
                }
            }
            return false;
        };
        if (overlaps(virtual_ranges) || overlaps(file_ranges))
            return ParseError::kSectionOverlap;

        // The entry point, when present, must land in a mapped region.
        if (impl_->entry_point != 0 &&
            impl_->region_for_rva(impl_->entry_point) == nullptr) {
            return ParseError::kUnmappedRva;
        }
        return ParseError::kOk;
    }

    ParseError parse_directories() noexcept {
        constexpr std::size_t kExport = 0;
        constexpr std::size_t kImport = 1;
        constexpr std::size_t kReloc = 5;
        constexpr std::size_t kSecurity = 4;

        ParseError error = validate_mapped_directories();
        if (error != ParseError::kOk) return error;

        if (!impl_->directories[kExport].empty()) {
            error = parse_exports(impl_->directories[kExport]);
            if (error != ParseError::kOk) return error;
        }
        if (!impl_->directories[kImport].empty()) {
            error = parse_imports(impl_->directories[kImport]);
            if (error != ParseError::kOk) return error;
        }
        if (!impl_->directories[kReloc].empty()) {
            error = parse_relocations(impl_->directories[kReloc]);
            if (error != ParseError::kOk) return error;
        }
        if (!impl_->directories[kSecurity].empty()) {
            error = parse_certificates(impl_->directories[kSecurity]);
            if (error != ParseError::kOk) return error;
        }
        return ParseError::kOk;
    }

    // Every non-security directory must point at a fully mapped RVA range.
    ParseError validate_mapped_directories() noexcept {
        for (std::size_t i = 0; i < kImageDirectoryEntries; ++i) {
            const DataDirectory& dir = impl_->directories[i];
            if (dir.empty()) continue;
            if (i == 4) {
                // Security directory is (file offset, size), validated later.
                continue;
            }
            if (!sum_fits_u32(dir.rva, dir.size))
                return ParseError::kDirectoryUnmapped;
            std::span<const std::byte> mapped;
            if (!impl_->rva_range(dir.rva, dir.size, mapped))
                return ParseError::kDirectoryUnmapped;
        }
        return ParseError::kOk;
    }

    // Walk one thunk array (ILT or IAT). `table_rva` must already be mapped.
    // Bounds come from the containing section/region, and every entry is
    // re-validated against it.
    ParseError walk_thunks(std::uint32_t table_rva, bool is64,
                           std::vector<ImportFunction>& functions) noexcept {
        const std::size_t entry_size = is64 ? 8 : 4;
        const PeImage::Impl* target = impl_.get();

        for (std::size_t index = 0;; ++index) {
            std::uint64_t entry_value = 0;
            std::uint32_t entry_rva = 0;
            std::uint64_t slot_offset =
                static_cast<std::uint64_t>(index) * entry_size;
            if (slot_offset + entry_size > 0xffffffffull ||
                !sum_fits_u32(table_rva,
                              static_cast<std::uint32_t>(slot_offset))) {
                return ParseError::kImportChainTooLong;
            }
            entry_rva = table_rva + static_cast<std::uint32_t>(slot_offset);
            std::span<const std::byte> slot;
            if (!impl_->rva_range(entry_rva,
                                  static_cast<std::uint32_t>(entry_size),
                                  slot)) {
                return ParseError::kImportTruncated;
            }
            std::memcpy(&entry_value, slot.data(), entry_size);
            if (entry_value == 0) break; // NUL terminator

            ImportFunction function{};
            std::uint64_t ordinal_flag = is64 ? kOrdinalFlag64 : kOrdinalFlag32;
            if ((entry_value & ordinal_flag) != 0) {
                function.by_ordinal = true;
                function.ordinal =
                    static_cast<std::uint16_t>(entry_value & 0xffff);
            } else {
                std::uint32_t name_table_rva =
                    static_cast<std::uint32_t>(entry_value);
                std::span<const std::byte> hint_bytes;
                if (!impl_->rva_range(name_table_rva, 2, hint_bytes))
                    return ParseError::kImportTruncated;
                std::uint16_t hint = 0;
                std::memcpy(&hint, hint_bytes.data(), sizeof(hint));
                std::string_view imported_name;
                if (!sum_fits_u32(name_table_rva, 2))
                    return ParseError::kImportNameTruncated;
                ParseError name_error =
                    impl_->rva_cstring(name_table_rva + 2, imported_name);
                if (name_error != ParseError::kOk) {
                    return name_error == ParseError::kUnmappedRva
                               ? ParseError::kImportNameTruncated
                               : name_error;
                }
                if (imported_name.empty())
                    return ParseError::kImportNameTruncated;
                function.hint = hint;
                function.name = imported_name;
            }
            functions.push_back(function);

            // Defensive hard cap: one function per entry_size bytes cannot
            // exceed the file size.
            if (functions.size() * entry_size > target->file_size)
                return ParseError::kImportChainTooLong;
        }
        return ParseError::kOk;
    }

    ParseError parse_imports(const DataDirectory& directory) noexcept {
        if (directory.size < sizeof(RawImportDescriptor))
            return ParseError::kImportTruncated;

        const bool is64 = impl_->pe32_plus;
        std::size_t descriptor_offset = impl_->rva_to_offset(directory.rva);
        if (descriptor_offset == PeImage::npos)
            return ParseError::kDirectoryUnmapped;

        std::size_t descriptor_count =
            directory.size / sizeof(RawImportDescriptor);
        bool terminated = false;

        for (std::size_t i = 0; i < descriptor_count; ++i) {
            RawImportDescriptor descriptor{};
            std::size_t at =
                descriptor_offset + i * sizeof(RawImportDescriptor);
            if (!cur_.read_at(at, descriptor))
                return ParseError::kImportTruncated;

            if (descriptor.original_first_thunk == 0 &&
                descriptor.first_thunk == 0 && descriptor.name == 0) {
                terminated = true;
                break;
            }

            std::string_view dll_name;
            ParseError name_error = impl_->rva_cstring(descriptor.name, dll_name);
            if (name_error != ParseError::kOk)
                return ParseError::kImportNameTruncated;

            ImportDll dll;
            dll.name = dll_name;

            std::uint32_t thunk_rva =
                descriptor.original_first_thunk != 0
                    ? descriptor.original_first_thunk
                    : descriptor.first_thunk;
            if (thunk_rva == 0)
                return ParseError::kImportTruncated;
            if (impl_->region_for_rva(thunk_rva) == nullptr){
                return ParseError::kUnmappedRva;
            }

            ParseError thunk_error = walk_thunks(thunk_rva, is64, dll.functions);
            if (thunk_error != ParseError::kOk) return thunk_error;
            impl_->imports.push_back(std::move(dll));
        }

        if (!terminated) return ParseError::kImportTruncated;
        return ParseError::kOk;
    }

    static bool ieq(char a, char b) noexcept {
        auto lower = [](char c) noexcept -> char {
            return (c >= 'A' && c <= 'Z')
                       ? static_cast<char>(c + ('a' - 'A'))
                       : c;
        };
        return lower(a) == lower(b);
    }

    static bool ieq_prefix(std::string_view value,
                           std::string_view prefix) noexcept {
        if (value.size() < prefix.size()) return false;
        for (std::size_t i = 0; i < prefix.size(); ++i) {
            if (!ieq(value[i], prefix[i])) return false;
        }
        return true;
    }

    ParseError parse_exports(const DataDirectory& directory) noexcept {
        if (directory.size < sizeof(RawExportDirectory))
            return ParseError::kExportTruncated;

        std::size_t dir_offset = impl_->rva_to_offset(directory.rva);
        if (dir_offset == PeImage::npos)
            return ParseError::kDirectoryUnmapped;
        RawExportDirectory ed{};
        if (!cur_.read_at(dir_offset, ed))
            return ParseError::kExportTruncated;

        std::string_view dll_name;
        ParseError name_error = impl_->rva_cstring(ed.name, dll_name);
        if (name_error != ParseError::kOk)
            return ParseError::kExportTruncated;
        impl_->export_dll_name = dll_name;

        // Table size caps: every entry is 4 bytes, so a table larger than the
        // file itself cannot be genuine. Overflow-safe in uint64.
        std::uint64_t func_count = ed.number_of_functions;
        std::uint64_t name_count = ed.number_of_names;
        if (func_count > size_ / 4 || name_count > size_ / 4 ||
            static_cast<std::uint64_t>(ed.base) + func_count > 0xffffffffull) {
            return ParseError::kExportTruncated;
        }

        std::span<const std::byte> eat;
        std::span<const std::byte> name_table;
        std::span<const std::byte> ordinal_table;
        if (!impl_->rva_range(ed.address_of_functions,
                              static_cast<std::uint32_t>(func_count * 4), eat) ||
            !impl_->rva_range(ed.address_of_names,
                              static_cast<std::uint32_t>(name_count * 4),
                              name_table) ||
            !impl_->rva_range(ed.address_of_name_ordinals,
                              static_cast<std::uint32_t>(name_count * 2),
                              ordinal_table)) {
            return ParseError::kExportTruncated;
        }

        impl_->exports.resize(static_cast<std::size_t>(func_count));
        std::size_t eat_offset = impl_->rva_to_offset(ed.address_of_functions);

        for (std::uint32_t i = 0; i < func_count; ++i) {
            std::uint32_t function_rva = 0;
            if (!cur_.read_at(eat_offset + i * 4u, function_rva))
                return ParseError::kExportTruncated;

            ExportFunction& function = impl_->exports[i];
            function.ordinal = ed.base + i;
            function.rva = function_rva;
            if (function_rva == 0) continue; // unallocated ordinal hole

            if (impl_->region_for_rva(function_rva) == nullptr) {
                return ParseError::kUnmappedRva;
            }
            // Forwarder strings live between the export directory structure
            // and the export address table, whereas genuine code/data RVAs
            // point elsewhere. This does not depend on the declared Size.
            bool inside_export_dir =
                function_rva >= directory.rva &&
                function_rva < ed.address_of_functions;
            if (inside_export_dir) {
                std::string_view forwarder;
                ParseError forward_error =
                    impl_->rva_cstring(function_rva, forwarder);
                if (forward_error != ParseError::kOk)
                    return ParseError::kForwarderTruncated;
                if (forwarder.empty())
                    return ParseError::kForwarderTruncated;
                function.forwarded = true;
                function.forwarder = forwarder;
            }
        }

        std::size_t names_offset = impl_->rva_to_offset(ed.address_of_names);
        std::size_t ordinals_offset =
            impl_->rva_to_offset(ed.address_of_name_ordinals);
        for (std::uint32_t i = 0; i < name_count; ++i) {
            std::uint32_t name_rva = 0;
            std::uint16_t biased_ordinal = 0;
            if (!cur_.read_at(names_offset + i * 4u, name_rva) ||
                !cur_.read_at(ordinals_offset + i * 2u, biased_ordinal)) {
                return ParseError::kExportTruncated;
            }
            if (biased_ordinal >= func_count)
                return ParseError::kExportTruncated;
            std::string_view export_name;
            ParseError string_error =
                impl_->rva_cstring(name_rva, export_name);
            if (string_error != ParseError::kOk)
                return ParseError::kExportTruncated;
            if (export_name.empty())
                return ParseError::kExportTruncated;
            impl_->exports[biased_ordinal].name = export_name;
        }

        return resolve_forwarders();
    }

    // Resolve intra-module forwarder chains and reject any cycle. Forwarders
    // naming another module (e.g. "other.dll!Foo") are recorded as-is.
    ParseError resolve_forwarders() noexcept {
        const std::string_view module_name = impl_->export_dll_name;
        const std::size_t dot = module_name.find('.');
        const std::string_view module_stem =
            dot == std::string_view::npos ? module_name
                                          : module_name.substr(0, dot);

        auto find_index = [&](std::string_view target) noexcept -> long {
            for (std::size_t i = 0; i < impl_->exports.size(); ++i) {
                if (impl_->exports[i].name == target)
                    return static_cast<long>(i);
            }
            return -1;
        };

        for (std::size_t start = 0; start < impl_->exports.size(); ++start) {
            ExportFunction& first = impl_->exports[start];
            if (!first.forwarded) continue;

            std::string_view spec = first.forwarder;
            std::size_t separator = spec.find('.');
            if (separator == std::string_view::npos)
                return ParseError::kForwarderTruncated;

            std::string_view forward_module = spec.substr(0, separator);
            std::string_view target_symbol = spec.substr(separator + 1);

            const bool intra_module =
                ieq_prefix(forward_module, module_stem) &&
                forward_module.size() == module_stem.size();
            if (!intra_module) continue; // cross-module: nothing to walk

            std::unordered_set<std::size_t> visited;
            visited.insert(start);
            long current = find_index(target_symbol);
            std::size_t depth = 0;
            while (current >= 0 &&
                   impl_->exports[static_cast<std::size_t>(current)]
                       .forwarded) {
                if (++depth > kMaxForwarderDepth ||
                    !visited.insert(static_cast<std::size_t>(current)).second) {
                    return ParseError::kForwarderCycle;
                }
                std::string_view next_spec =
                    impl_->exports[static_cast<std::size_t>(current)]
                        .forwarder;
                std::size_t next_sep = next_spec.find('.');
                if (next_sep == std::string_view::npos)
                    return ParseError::kForwarderTruncated;
                std::string_view next_module = next_spec.substr(0, next_sep);
                std::string_view next_target = next_spec.substr(next_sep + 1);
                if (!(ieq_prefix(next_module, module_stem) &&
                      next_module.size() == module_stem.size())) {
                    break; // chain leaves the module: not a cycle
                }
                current = find_index(next_target);
            }
            if (current < 0) {
                // Unresolved intra-module target: not a cycle, keep record.
                continue;
            }
        }
        return ParseError::kOk;
    }

    ParseError parse_relocations(const DataDirectory& directory) noexcept {
        if (directory.size < sizeof(RawBaseRelocation))
            return ParseError::kRelocTruncated;

        std::size_t base_offset = impl_->rva_to_offset(directory.rva);
        if (base_offset == PeImage::npos)
            return ParseError::kDirectoryUnmapped;

        std::uint32_t consumed = 0;
        while (consumed < directory.size) {
            if (directory.size - consumed < sizeof(RawBaseRelocation))
                return ParseError::kRelocTruncated;
            RawBaseRelocation block{};
            if (!cur_.read_at(base_offset + consumed, block))
                return ParseError::kRelocTruncated;

            if (block.size_of_block < sizeof(RawBaseRelocation))
                return ParseError::kRelocTruncated;
            if (block.size_of_block % 4 != 0)
                return ParseError::kRelocTruncated;
            if (static_cast<std::uint64_t>(consumed) + block.size_of_block >
                directory.size) {
                return ParseError::kRelocTruncated;
            }
            if (!sum_fits_u32(block.virtual_address,
                              block.size_of_block - sizeof(RawBaseRelocation))) {
                return ParseError::kRelocTruncated;
            }

            std::uint32_t entry_bytes =
                block.size_of_block - sizeof(RawBaseRelocation);
            std::span<const std::byte> entry_span;
            // Entries immediately follow the 8 byte block header at the
            // block's own RVA, not at the page RVA.
            if (!sum_fits_u32(directory.rva,
                              static_cast<std::uint32_t>(consumed +
                                                         sizeof(RawBaseRelocation)))) {
                return ParseError::kRelocTruncated;
            }
            std::uint32_t entries_rva =
                directory.rva + consumed +
                static_cast<std::uint32_t>(sizeof(RawBaseRelocation));
            if (!impl_->rva_range(entries_rva, entry_bytes, entry_span))
                return ParseError::kRelocTruncated;

            RelocBlock parsed;
            parsed.page_rva = block.virtual_address;
            parsed.entries = entry_span;
            impl_->relocations.push_back(parsed);
            consumed += block.size_of_block;
        }
        return ParseError::kOk;
    }

    ParseError parse_certificates(const DataDirectory& directory) noexcept {
        // Security data directory: virtual_address = raw file offset.
        std::uint64_t start = directory.rva;
        std::uint64_t length = directory.size;
        if (start % 8 != 0)
            return ParseError::kCertificateMisaligned;
        if (length < sizeof(RawWinCertificate))
            return ParseError::kCertificateOverflow;
        if (start + length > size_)
            return ParseError::kCertificateOverflow;

        std::uint64_t cursor = start;
        const std::uint64_t end = start + length;
        while (cursor < end) {
            if (end - cursor < sizeof(RawWinCertificate))
                return ParseError::kCertificateOverflow;
            RawWinCertificate header{};
            if (!cur_.read_at(static_cast<std::size_t>(cursor), header))
                return ParseError::kCertificateOverflow;
            if (header.length < sizeof(RawWinCertificate))
                return ParseError::kCertificateOverflow;
            if (header.length % 8 != 0)
                return ParseError::kCertificateMisaligned;
            if (cursor + header.length > end)
                return ParseError::kCertificateOverflow;

            CertificateEntry entry;
            entry.length = header.length;
            entry.revision = header.revision;
            entry.certificate_type = header.certificate_type;
            std::uint32_t payload =
                header.length - static_cast<std::uint32_t>(sizeof(header));
            entry.data = cur_.bytes(
                static_cast<std::size_t>(cursor) + sizeof(header), payload);
            impl_->certificates.push_back(entry);
            cursor += header.length;
        }
        return ParseError::kOk;
    }

    ParseError build_authenticode() noexcept {
        AuthenticodeInfo& info = impl_->authenticode;

        std::size_t checksum_file_offset =
            opt_header_offset_ + offsetof(RawOptionalHeader32, check_sum);
        info.checksum_field =
            cur_.bytes(checksum_file_offset, sizeof(std::uint32_t));

        if (data_dir_count_ > 4) {
            std::size_t security_entry_offset =
                data_dir_offset_ + 4 * sizeof(RawDataDirectory);
            info.security_entry =
                cur_.bytes(security_entry_offset, sizeof(RawDataDirectory));
        }

        const DataDirectory& security = impl_->directories[4];
        if (!security.empty()) {
            info.certificate_table = cur_.bytes(security.rva, security.size);
        }

        struct Interval {
            std::size_t begin;
            std::size_t end;
        };
        std::vector<Interval> excluded;
        if (!info.checksum_field.empty()) {
            excluded.push_back({checksum_file_offset,
                                checksum_file_offset + 4});
        }
        if (!info.security_entry.empty()) {
            std::size_t begin =
                data_dir_offset_ + 4 * sizeof(RawDataDirectory);
            excluded.push_back({begin, begin + sizeof(RawDataDirectory)});
        }
        if (!info.certificate_table.empty()) {
            excluded.push_back({security.rva,
                                security.rva + security.size});
        }
        std::sort(excluded.begin(), excluded.end(),
                  [](const Interval& a, const Interval& b) {
                      return a.begin < b.begin;
                  });

        std::size_t position = 0;
        for (const Interval& interval : excluded) {
            if (interval.begin > position) {
                info.hash_parts.push_back(cur_.bytes(
                    position, interval.begin - position));
            }
            position = std::max(position, interval.end);
        }
        if (position < size_) {
            info.hash_parts.push_back(cur_.bytes(position, size_ - position));
        }
        return ParseError::kOk;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Public PeImage facade
// ---------------------------------------------------------------------------
PeImage::PeImage(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
PeImage::~PeImage() = default;
PeImage::PeImage(PeImage&&) noexcept = default;
PeImage& PeImage::operator=(PeImage&&) noexcept = default;

std::uint32_t PeImage::e_lfanew() const noexcept { return impl_->dos_lfanew; }
Machine PeImage::machine() const noexcept { return impl_->machine; }
std::uint16_t PeImage::section_count() const noexcept {
    return impl_->coff_section_count;
}
std::uint32_t PeImage::time_date_stamp() const noexcept {
    return impl_->time_date_stamp;
}
std::uint32_t PeImage::characteristics() const noexcept {
    return impl_->coff_characteristics;
}
Magic PeImage::magic() const noexcept { return impl_->magic; }
bool PeImage::is_pe32_plus() const noexcept { return impl_->pe32_plus; }
std::uint64_t PeImage::image_base() const noexcept {
    return impl_->image_base;
}
std::uint32_t PeImage::entry_point_rva() const noexcept {
    return impl_->entry_point;
}
std::uint32_t PeImage::section_alignment() const noexcept {
    return impl_->section_alignment;
}
std::uint32_t PeImage::file_alignment() const noexcept {
    return impl_->file_alignment;
}
std::uint32_t PeImage::size_of_image() const noexcept {
    return impl_->size_of_image;
}
std::uint32_t PeImage::size_of_headers() const noexcept {
    return impl_->size_of_headers;
}
std::uint16_t PeImage::subsystem() const noexcept {
    return impl_->subsystem;
}
std::uint16_t PeImage::dll_characteristics() const noexcept {
    return impl_->dll_characteristics;
}
std::uint32_t PeImage::checksum() const noexcept {
    return impl_->check_sum;
}

const DataDirectory& PeImage::data_directory(std::size_t index) const {
    static const DataDirectory empty_directory;
    if (index >= kImageDirectoryEntries) return empty_directory;
    return impl_->directories[index];
}

std::span<const SectionInfo> PeImage::sections() const noexcept {
    return impl_->sections;
}

std::size_t PeImage::rva_to_offset(std::uint32_t rva) const noexcept {
    return impl_->rva_to_offset(rva);
}

bool PeImage::rva_bytes(std::uint32_t rva, std::uint32_t size,
                        std::span<const std::byte>& out) const noexcept {
    return impl_->rva_range(rva, size, out);
}

std::span<const ImportDll> PeImage::imports() const noexcept {
    return impl_->imports;
}
std::span<const ExportFunction> PeImage::exports() const noexcept {
    return impl_->exports;
}
const std::string_view& PeImage::export_dll_name() const noexcept {
    return impl_->export_dll_name;
}
std::span<const RelocBlock> PeImage::relocations() const noexcept {
    return impl_->relocations;
}
std::span<const CertificateEntry> PeImage::certificates() const noexcept {
    return impl_->certificates;
}
const AuthenticodeInfo& PeImage::authenticode() const noexcept {
    return impl_->authenticode;
}

std::uint8_t PeImage::reloc_type(std::uint16_t entry) noexcept {
    return static_cast<std::uint8_t>((entry >> 12) & 0x0f);
}
std::uint16_t PeImage::reloc_offset(std::uint16_t entry) noexcept {
    return static_cast<std::uint16_t>(entry & 0x0fffu);
}

std::span<const std::byte> PeImage::raw() const noexcept {
    return {reinterpret_cast<const std::byte*>(impl_->data),
            impl_->file_size};
}

const char* to_string(ParseError error) noexcept {
    switch (error) {
    case ParseError::kOk: return "ok";
    case ParseError::kTruncated: return "truncated";
    case ParseError::kBadDosSignature: return "bad DOS signature";
    case ParseError::kBadPeOffset: return "e_lfanew beyond file";
    case ParseError::kPeOffsetOverlap: return "e_lfanew overlaps DOS header";
    case ParseError::kBadPeSignature: return "bad PE signature";
    case ParseError::kBadMachine: return "bad machine";
    case ParseError::kNoSections: return "image has no sections";
    case ParseError::kBadOptionalMagic: return "bad optional header magic";
    case ParseError::kOptionalHeaderShort: return "optional header too short";
    case ParseError::kDataDirCountInvalid: return "invalid data directory count";
    case ParseError::kBadAlignment: return "invalid alignment";
    case ParseError::kBadSizeOfHeaders: return "bad SizeOfHeaders";
    case ParseError::kBadSizeOfImage: return "bad SizeOfImage";
    case ParseError::kSectionTableTruncated: return "section table truncated";
    case ParseError::kBadSection: return "bad section header";
    case ParseError::kSectionOverlap: return "section overlap";
    case ParseError::kUnmappedRva: return "unmapped RVA";
    case ParseError::kRangeNotContiguous: return "range crosses sections";
    case ParseError::kImportTruncated: return "import table truncated";
    case ParseError::kImportNameTruncated: return "import name truncated";
    case ParseError::kImportChainTooLong: return "import chain too long";
    case ParseError::kExportTruncated: return "export table truncated";
    case ParseError::kForwarderTruncated: return "forwarder string truncated";
    case ParseError::kForwarderCycle: return "forwarder cycle";
    case ParseError::kRelocTruncated: return "relocation truncated";
    case ParseError::kCertificateOverflow: return "certificate out of bounds";
    case ParseError::kCertificateMisaligned: return "certificate misaligned";
    case ParseError::kDirectoryUnmapped: return "directory unmapped";
    case ParseError::kUnsupported: return "unsupported image";
    }
    return "unknown";
}

ParseError parse(std::span<const std::byte> image,
                 std::unique_ptr<PeImage>& out) noexcept {
    try {
        out.reset();
        Parser parser(reinterpret_cast<const std::uint8_t*>(image.data()),
                      image.size());
        ParseError error = parser.run();
        if (error != ParseError::kOk) {
            out.reset();
            return error;
        }
        out.reset(new PeImage(parser.take()));
        return ParseError::kOk;
    } catch (const std::bad_alloc&) {
        out.reset();
        return ParseError::kUnsupported;
    } catch (...) {
        out.reset();
        return ParseError::kUnsupported;
    }
}

ParseError parse(const void* data, std::size_t size,
                 std::unique_ptr<PeImage>& out) noexcept {
    if (data == nullptr && size != 0) {
        out.reset();
        return ParseError::kTruncated;
    }
    return parse(std::span<const std::byte>(
                     static_cast<const std::byte*>(data), size),
                 out);
}

} // namespace pe_safe
