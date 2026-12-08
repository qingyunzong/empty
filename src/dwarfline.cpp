#include "dwarfline/dwarfline.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <optional>

namespace dwarfline {

namespace {

using std::size_t;
using std::uint16_t;
using std::uint32_t;
using std::uint64_t;
using std::uint8_t;

constexpr size_t kMaxLebBytes = 10;
constexpr size_t kPoolChunkSize = 4096;

// ---------------------------------------------------------------------------
// Checked 64-bit arithmetic. Every operation on attacker controlled data is
// funnelled through these helpers; no operation relies on signed overflow.
// ---------------------------------------------------------------------------
bool checkedAdd(uint64_t a, uint64_t b, uint64_t& out) noexcept {
    return __builtin_add_overflow(a, b, &out);
}
bool checkedMul(uint64_t a, uint64_t b, uint64_t& out) noexcept {
    return __builtin_mul_overflow(a, b, &out);
}

// Apply a signed line increment to an unsigned line register without signed
// overflow UB; reject results outside the uint32 row range.
bool checkedLineAdvance(uint64_t current, int64_t increment,
                        uint64_t& next) noexcept {
    constexpr uint64_t kMaxLine =
        static_cast<uint64_t>(std::numeric_limits<uint32_t>::max());
    if (increment >= 0) {
        const uint64_t add = static_cast<uint64_t>(increment);
        if (current > kMaxLine || add > kMaxLine - current) return false;
        next = current + add;
        return true;
    }
    const uint64_t sub = static_cast<uint64_t>(-(increment + 1)) + 1;
    if (current < sub) return false;
    next = current - sub;
    return true;
}

// ---------------------------------------------------------------------------
// Bounded byte cursor. Every read is range checked against the owning span;
// there is no way to touch memory outside the supplied section.
// ---------------------------------------------------------------------------
class Cursor {
public:
    explicit Cursor(Bytes data) noexcept : data_(data), pos_(0) {}
    Cursor(Bytes data, size_t start, size_t length)
        : data_(data.subspan(start, length)), pos_(0) {}

    [[nodiscard]] size_t tell() const noexcept { return pos_; }
    [[nodiscard]] size_t remaining() const noexcept { return data_.size() - pos_; }
    [[nodiscard]] bool eof() const noexcept { return pos_ >= data_.size(); }
    [[nodiscard]] Bytes span() const noexcept { return data_; }

    bool skip(size_t n) noexcept {
        if (n > remaining()) return false;
        pos_ += n;
        return true;
    }

    bool readByte(uint8_t& out) noexcept {
        if (eof()) return false;
        out = data_[pos_++];
        return true;
    }

    bool readBytes(size_t n, Bytes& out) noexcept {
        if (n > remaining()) return false;
        out = data_.subspan(pos_, n);
        pos_ += n;
        return true;
    }

    bool readU16(uint16_t& out) noexcept {
        Bytes b;
        if (!readBytes(2, b)) return false;
        out = uint16_t(b[0]) | uint16_t(b[1] << 8);
        return true;
    }

    bool readU32(uint32_t& out) noexcept {
        Bytes b;
        if (!readBytes(4, b)) return false;
        out = uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) |
              (uint32_t(b[3]) << 24);
        return true;
    }

    bool readU64(uint64_t& out) noexcept {
        Bytes b;
        if (!readBytes(8, b)) return false;
        uint64_t v = 0;
        for (int i = 7; i >= 0; --i) v = (v << 8) | b[i];
        return (out = v), true;
    }

    // Generic fixed-size little-endian integer (1/2/4/8 bytes).
    bool readFixed(uint8_t byteSize, uint64_t& out) noexcept {
        switch (byteSize) {
        case 1: {
            uint8_t v;
            if (!readByte(v)) return false;
            out = v;
            return true;
        }
        case 2: {
            uint16_t v;
            if (!readU16(v)) return false;
            out = v;
            return true;
        }
        case 4: {
            uint32_t v;
            if (!readU32(v)) return false;
            out = v;
            return true;
        }
        case 8:
            return readU64(out);
        default:
            return false;
        }
    }

    bool readCString(std::string_view& out) noexcept {
        size_t end = pos_;
        while (end < data_.size() && data_[end] != 0) ++end;
        if (end >= data_.size()) return false;
        out = std::string_view(
            reinterpret_cast<const char*>(data_.data() + pos_), end - pos_);
        pos_ = end + 1;
        return true;
    }

private:
    Bytes data_;
    size_t pos_;
};

// ULEB128 with a hard 10-byte cap and strict 64-bit overflow rejection.
ErrorCode readULEB(Cursor& cursor, uint64_t& out) noexcept {
    uint64_t result = 0;
    unsigned shift = 0;
    for (size_t i = 0; i < kMaxLebBytes; ++i) {
        uint8_t byte;
        if (!cursor.readByte(byte)) return ErrorCode::Truncated;
        const uint8_t payload = byte & 0x7f;
        if (i == kMaxLebBytes - 1) {
            // shift == 63: a single payload bit remains.
            if (byte & 0x80) return ErrorCode::LebTooLong;
            if (payload > 1) return ErrorCode::LebOverflow;
            result |= uint64_t(payload) << 63;
            out = result;
            return ErrorCode::Ok;
        }
        // shift is at most 56 here, so the 7-bit payload cannot overflow.
        result |= uint64_t(payload) << shift;
        if (!(byte & 0x80)) {
            out = result;
            return ErrorCode::Ok;
        }
        shift += 7;
    }
    return ErrorCode::LebTooLong;
}

// SLEB128 with the same cap; the 10th byte must be sign-bit canonical.
ErrorCode readSLEB(Cursor& cursor, int64_t& out) noexcept {
    uint64_t result = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    for (size_t i = 0; i < kMaxLebBytes; ++i) {
        if (!cursor.readByte(byte)) return ErrorCode::Truncated;
        const uint8_t payload = byte & 0x7f;
        if (i == kMaxLebBytes - 1) {
            if (byte & 0x80) return ErrorCode::LebTooLong;
            const bool negative = (payload & 0x40) != 0;
            const uint8_t expected = negative ? 0x7f : 0x00;
            // bits 6..1 must all equal the sign bit
            if ((payload & 0x7e) != (expected & 0x7e))
                return ErrorCode::LebOverflow;
            result |= uint64_t(payload & 0x1) << 63;
            out = static_cast<int64_t>(result);
            return ErrorCode::Ok;
        }
        result |= uint64_t(payload) << shift;
        if (!(byte & 0x80)) {
            shift += 7;
            if (shift < 64 && (byte & 0x40))
                result |= (~uint64_t(0)) << shift;  // sign extend, shift < 64
            out = static_cast<int64_t>(result);
            return ErrorCode::Ok;
        }
        shift += 7;
    }
    return ErrorCode::LebTooLong;
}

// ---------------------------------------------------------------------------
// Memory budget accounting. The state machine owns nothing beyond these
// pools; exceeding the configured cap fails cleanly instead of throwing.
// ---------------------------------------------------------------------------
struct Budget {
    size_t used = 0;
    const size_t cap;
    explicit Budget(size_t capacity) noexcept : cap(capacity) {}

    ErrorCode charge(size_t bytes) noexcept {
        size_t next;
        if (__builtin_add_overflow(used, bytes, &next) || next > cap)
            return ErrorCode::MemoryBudgetExceeded;
        used = next;
        return ErrorCode::Ok;
    }

    template <typename T>
    ErrorCode growCapacity(size_t oldCap, size_t newCap) noexcept {
        size_t oldBytes, newBytes;
        if (__builtin_mul_overflow(oldCap, sizeof(T), &oldBytes) ||
            __builtin_mul_overflow(newCap, sizeof(T), &newBytes) ||
            newBytes < oldBytes)
            return ErrorCode::ArithmeticOverflow;
        return charge(newBytes - oldBytes);
    }
};

// Append-only pool made of fixed chunks; handed-out string_views stay valid
// because individual chunks are never reallocated.
class StringPool {
public:
    StringPool(std::vector<std::vector<char>>& chunks, Budget& budget) noexcept
        : chunks_(chunks), budget_(budget) {}

    ErrorCode append(Bytes bytes, std::string_view& out) {
        if (bytes.empty()) {
            out = {};
            return ErrorCode::Ok;
        }
        if (budget_.charge(bytes.size()) != ErrorCode::Ok)
            return ErrorCode::MemoryBudgetExceeded;
        if (chunks_.empty() ||
            chunks_.back().capacity() - chunks_.back().size() < bytes.size()) {
            const size_t chunkSize = std::max(kPoolChunkSize, bytes.size());
            if (budget_.charge(chunkSize - bytes.size()) != ErrorCode::Ok)
                return ErrorCode::MemoryBudgetExceeded;
            chunks_.emplace_back();
            chunks_.back().reserve(chunkSize);
        }
        auto& chunk = chunks_.back();
        const size_t start = chunk.size();
        chunk.insert(chunk.end(), bytes.begin(), bytes.end());
        out = std::string_view(chunk.data() + start, bytes.size());
        return ErrorCode::Ok;
    }

private:
    std::vector<std::vector<char>>& chunks_;
    Budget& budget_;
};

template <typename T>
ErrorCode pushBudgeted(std::vector<T>& vec, T value, Budget& budget) {
    if (vec.size() == vec.capacity()) {
        size_t newCap = vec.capacity() == 0 ? 16 : vec.capacity() * 2;
        if (newCap < vec.capacity()) return ErrorCode::ArithmeticOverflow;
        ErrorCode err = budget.growCapacity<T>(vec.capacity(), newCap);
        if (err != ErrorCode::Ok) return err;
        vec.reserve(newCap);
    }
    vec.push_back(std::move(value));
    return ErrorCode::Ok;
}

// ---------------------------------------------------------------------------
// DWARF form / line-content constants needed by v5 directory/file tables.
// ---------------------------------------------------------------------------
enum Form : uint16_t {
    DW_FORM_addr = 0x01,
    DW_FORM_block2 = 0x03,
    DW_FORM_block4 = 0x04,
    DW_FORM_data2 = 0x05,
    DW_FORM_data4 = 0x06,
    DW_FORM_data8 = 0x07,
    DW_FORM_string = 0x08,
    DW_FORM_block = 0x09,
    DW_FORM_block1 = 0x0a,
    DW_FORM_data1 = 0x0b,
    DW_FORM_flag = 0x0c,
    DW_FORM_sdata = 0x0d,
    DW_FORM_strp = 0x0e,
    DW_FORM_udata = 0x0f,
    DW_FORM_ref_addr = 0x10,
    DW_FORM_ref1 = 0x11,
    DW_FORM_ref2 = 0x12,
    DW_FORM_ref4 = 0x13,
    DW_FORM_data16 = 0x1e,
    DW_FORM_line_strp = 0x1f,
    DW_FORM_ref_sig8 = 0x20,
    DW_FORM_ref8 = 0x21,
    DW_FORM_strx = 0x25,
    DW_FORM_addrx = 0x26,
    DW_FORM_ref_sup4 = 0x27,
    DW_FORM_strp_sup = 0x28,
};

enum LineContent : uint64_t {
    DW_LNCT_path = 0x1,
    DW_LNCT_directory_index = 0x2,
    DW_LNCT_timestamp = 0x3,
    DW_LNCT_size = 0x4,
    DW_LNCT_MD5 = 0x5,
};

// Fixed on-wire size for a form; size == 0 means variable length. Returns
// false when the form cannot be evaluated from .debug_line alone.
bool fixedFormSize(uint16_t form, bool dwarf64, uint8_t addressSize,
                   size_t& size) noexcept {
    switch (form) {
    case DW_FORM_addr:
        if (addressSize == 0) return false;
        size = addressSize;
        return true;
    case DW_FORM_data1:
    case DW_FORM_ref1:
    case DW_FORM_flag:
        size = 1;
        return true;
    case DW_FORM_data2:
    case DW_FORM_ref2:
        size = 2;
        return true;
    case DW_FORM_data4:
    case DW_FORM_ref4:
    case DW_FORM_ref_sup4:
        size = 4;
        return true;
    case DW_FORM_data8:
    case DW_FORM_ref8:
    case DW_FORM_ref_sig8:
    case DW_FORM_ref_addr:
        size = 8;
        return true;
    case DW_FORM_data16:
        size = 16;
        return true;
    case DW_FORM_strp:
    case DW_FORM_line_strp:
    case DW_FORM_strp_sup:
        size = dwarf64 ? 8u : 4u;
        return true;
    case DW_FORM_string:
    case DW_FORM_udata:
    case DW_FORM_sdata:
    case DW_FORM_block:
    case DW_FORM_block1:
    case DW_FORM_block2:
    case DW_FORM_block4:
        size = 0;
        return true;
    // Indexed forms require the CU's .debug_addr/.debug_str_offsets base,
    // which is not derivable from .debug_line alone.
    case DW_FORM_strx:
    case DW_FORM_addrx:
    default:
        return false;
    }
}

struct ContentDescriptor {
    uint64_t type;
    uint16_t form;
};

// Read an unsigned integer value of any numeric/flag form.
ErrorCode readFormUInt(Cursor& cursor, uint16_t form,
                       [[maybe_unused]] bool dwarf64,
                       uint8_t addressSize, uint64_t& value) noexcept {
    switch (form) {
    case DW_FORM_data1:
    case DW_FORM_ref1:
    case DW_FORM_flag: {
        uint8_t v;
        if (!cursor.readByte(v)) return ErrorCode::Truncated;
        value = v;
        return ErrorCode::Ok;
    }
    case DW_FORM_data2:
    case DW_FORM_ref2: {
        uint16_t v;
        if (!cursor.readU16(v)) return ErrorCode::Truncated;
        value = v;
        return ErrorCode::Ok;
    }
    case DW_FORM_data4:
    case DW_FORM_ref4:
    case DW_FORM_ref_sup4: {
        uint32_t v;
        if (!cursor.readU32(v)) return ErrorCode::Truncated;
        value = v;
        return ErrorCode::Ok;
    }
    case DW_FORM_data8:
    case DW_FORM_ref8:
    case DW_FORM_ref_sig8:
    case DW_FORM_ref_addr:
        if (!cursor.readU64(value)) return ErrorCode::Truncated;
        return ErrorCode::Ok;
    case DW_FORM_addr:
        if (addressSize == 0 ||
            !cursor.readFixed(addressSize, value))
            return ErrorCode::Truncated;
        return ErrorCode::Ok;
    case DW_FORM_udata:
        return readULEB(cursor, value);
    case DW_FORM_sdata: {
        int64_t signedValue;
        ErrorCode err = readSLEB(cursor, signedValue);
        if (err != ErrorCode::Ok) return err;
        value = static_cast<uint64_t>(signedValue);
        return ErrorCode::Ok;
    }
    default:
        return ErrorCode::UnsupportedForm;
    }
}

// Skip any supported form's bytes without interpreting them.
ErrorCode skipForm(Cursor& cursor, uint16_t form, bool dwarf64,
                   uint8_t addressSize) noexcept {
    size_t fixed;
    if (!fixedFormSize(form, dwarf64, addressSize, fixed))
        return ErrorCode::UnsupportedForm;
    if (fixed != 0) {
        return cursor.skip(fixed) ? ErrorCode::Ok : ErrorCode::Truncated;
    }
    switch (form) {
    case DW_FORM_string: {
        std::string_view tmp;
        return cursor.readCString(tmp) ? ErrorCode::Ok : ErrorCode::Truncated;
    }
    case DW_FORM_udata: {
        uint64_t tmp;
        return readULEB(cursor, tmp);
    }
    case DW_FORM_sdata: {
        int64_t tmp;
        return readSLEB(cursor, tmp);
    }
    case DW_FORM_block1: {
        uint8_t len;
        if (!cursor.readByte(len)) return ErrorCode::Truncated;
        return cursor.skip(len) ? ErrorCode::Ok : ErrorCode::Truncated;
    }
    case DW_FORM_block2: {
        uint16_t len;
        if (!cursor.readU16(len)) return ErrorCode::Truncated;
        return cursor.skip(len) ? ErrorCode::Ok : ErrorCode::Truncated;
    }
    case DW_FORM_block4: {
        uint32_t len;
        if (!cursor.readU32(len)) return ErrorCode::Truncated;
        return cursor.skip(len) ? ErrorCode::Ok : ErrorCode::Truncated;
    }
    case DW_FORM_block: {
        uint64_t len;
        ErrorCode err = readULEB(cursor, len);
        if (err != ErrorCode::Ok) return err;
        if (len > cursor.remaining()) return ErrorCode::Truncated;
        return cursor.skip(static_cast<size_t>(len))
                   ? ErrorCode::Ok
                   : ErrorCode::Truncated;
    }
    default:
        return ErrorCode::UnsupportedForm;
    }
}

class Decoder {
public:
    Decoder(LineProgram& program, const DecodeOptions& options)
        : program_(program),
          options_(options),
          scratchBudget_(options.scratchBudget),
          rowBudget_(options.rowBudget),
          pool_(program.stringChunks, scratchBudget_) {}

    ErrorCode decode(Bytes section, size_t start) {
        section_ = section;
        Cursor cursor(section);
        if (!cursor.skip(start)) return ErrorCode::Truncated;

        uint32_t unitLength32;
        if (!cursor.readU32(unitLength32)) return ErrorCode::Truncated;
        bool dwarf64 = false;
        uint64_t unitLength;
        if (unitLength32 == 0xffffffffu) {
            // DWARF64 units: retained as an explicit rejection so fuzzers
            // never mis-parse a 64-bit length as a 32-bit one.
            return ErrorCode::UnsupportedDwarf;
        } else if (unitLength32 == 0u) {
            return ErrorCode::BadUnitLength;
        } else {
            dwarf64 = false;
            unitLength = unitLength32;
        }
        dwarf64_ = dwarf64;
        program_.dwarf64 = dwarf64;
        program_.unitOffset = start;

        const size_t unitBegin = cursor.tell();
        uint64_t tail;
        if (checkedAdd(static_cast<uint64_t>(unitBegin), unitLength, tail) ||
            tail > section.size())
            return ErrorCode::BadUnitLength;
        const size_t unitEnd = static_cast<size_t>(tail);
        program_.programEnd = unitEnd;
        unitCursor_.emplace(section, unitBegin, unitEnd - unitBegin);

        ErrorCode err = parseHeader();
        if (err != ErrorCode::Ok) return err;
        err = executeProgram(unitBegin, unitEnd);
        if (err != ErrorCode::Ok) return err;
        return finalize();
    }

private:
    LineProgram& program_;
    const DecodeOptions& options_;
    Budget scratchBudget_;
    Budget rowBudget_;
    StringPool pool_;
    Bytes section_;
    bool dwarf64_ = false;
    bool isVersion5_ = false;
    size_t headerEnd_ = 0;
    std::optional<Cursor> unitCursor_;
    std::vector<uint8_t> standardLengths_;
    std::vector<ContentDescriptor> dirDescriptors_;
    std::vector<ContentDescriptor> fileDescriptors_;

    Cursor& uc() { return *unitCursor_; }

    ErrorCode readReferencedString(Bytes table, uint64_t offset,
                                   std::string_view& out) {
        if (offset >= table.size()) return ErrorCode::StrOffsetOutOfRange;
        Cursor strCursor(table.subspan(offset));
        std::string_view view;
        if (!strCursor.readCString(view)) return ErrorCode::Truncated;
        return pool_.append(Bytes(reinterpret_cast<const uint8_t*>(view.data()),
                                  view.size()),
                            out);
    }

    ErrorCode readFormString(Cursor& cursor, uint16_t form,
                             std::string_view& out) {
        size_t fixed;
        if (!fixedFormSize(form, dwarf64_, program_.addressSize, fixed))
            return ErrorCode::UnsupportedForm;
        switch (form) {
        case DW_FORM_string:
            return cursor.readCString(out) ? ErrorCode::Ok
                                           : ErrorCode::Truncated;
        case DW_FORM_line_strp: {
            uint64_t offset;
            if (!cursor.readFixed(static_cast<uint8_t>(fixed), offset))
                return ErrorCode::Truncated;
            return readReferencedString(options_.lineStrSection, offset, out);
        }
        case DW_FORM_strp:
        case DW_FORM_strp_sup: {
            uint64_t offset;
            if (!cursor.readFixed(static_cast<uint8_t>(fixed), offset))
                return ErrorCode::Truncated;
            return readReferencedString(options_.strSection, offset, out);
        }
        default:
            return ErrorCode::UnsupportedForm;
        }
    }

    ErrorCode parseDescriptors(std::vector<ContentDescriptor>& descriptors) {
        uint64_t count;
        ErrorCode err = readULEB(uc(), count);
        if (err != ErrorCode::Ok) return err;
        if (count > uc().remaining()) return ErrorCode::Truncated;
        for (uint64_t i = 0; i < count; ++i) {
            ContentDescriptor descriptor;
            err = readULEB(uc(), descriptor.type);
            if (err != ErrorCode::Ok) return err;
            uint64_t formValue;
            err = readULEB(uc(), formValue);
            if (err != ErrorCode::Ok) return err;
            if (formValue > std::numeric_limits<uint16_t>::max())
                return ErrorCode::UnsupportedForm;
            descriptor.form = static_cast<uint16_t>(formValue);
            size_t dummy;
            if (!fixedFormSize(descriptor.form, dwarf64_,
                               program_.addressSize, dummy))
                return ErrorCode::UnsupportedForm;
            err = pushBudgeted(descriptors, descriptor, scratchBudget_);
            if (err != ErrorCode::Ok) return err;
        }
        return ErrorCode::Ok;
    }

    // Read one v5-style path entry according to the descriptor table.
    ErrorCode parsePathEntry(const std::vector<ContentDescriptor>& descriptors,
                             bool isFile, uint64_t rawIdx) {
        FileEntry file;
        DirEntry dir;
        bool havePath = false;
        bool haveDir = false;
        for (const ContentDescriptor& descriptor : descriptors) {
            Cursor& cursor = uc();
            switch (descriptor.type) {
            case DW_LNCT_path: {
                std::string_view path;
                ErrorCode err = readFormString(cursor, descriptor.form, path);
                if (err != ErrorCode::Ok) return err;
                if (isFile) {
                    file.name = path;
                } else {
                    dir.path = path;
                    dir.rawIdx = rawIdx;
                }
                havePath = true;
                break;
            }
            case DW_LNCT_directory_index: {
                uint64_t index;
                ErrorCode err =
                    readFormUInt(cursor, descriptor.form, dwarf64_,
                                 program_.addressSize, index);
                if (err != ErrorCode::Ok) return err;
                file.rawDirIdx = index;
                // v5 directory indices are 0-based; an unresolved index is
                // legal (compilers emit sparse tables), keep it but leave the
                // resolved path empty instead of rejecting the whole unit.
                if (index < program_.directories.size())
                    file.dir = program_.directories[static_cast<size_t>(index)]
                                  .path;
                haveDir = true;
                break;
            }
            case DW_LNCT_timestamp: {
                uint64_t value;
                ErrorCode err =
                    readFormUInt(cursor, descriptor.form, dwarf64_,
                                 program_.addressSize, value);
                if (err != ErrorCode::Ok) return err;
                file.mtime = value;
                break;
            }
            case DW_LNCT_size: {
                uint64_t value;
                ErrorCode err =
                    readFormUInt(cursor, descriptor.form, dwarf64_,
                                 program_.addressSize, value);
                if (err != ErrorCode::Ok) return err;
                file.size = value;
                break;
            }
            default: {
                // MD5 and vendor content types: consume and discard.
                ErrorCode err = skipForm(cursor, descriptor.form, dwarf64_,
                                         program_.addressSize);
                if (err != ErrorCode::Ok) return err;
                break;
            }
            }
        }
        if (!havePath) return ErrorCode::Truncated;
        if (isFile) {
            if (!haveDir) file.rawDirIdx = 0;
            file.rawIdx = rawIdx;
            return pushBudgeted(program_.files, file, scratchBudget_);
        }
        return pushBudgeted(program_.directories, dir, scratchBudget_);
    }

    ErrorCode parsePathTable(const std::vector<ContentDescriptor>& descriptors,
                             bool isFile) {
        uint64_t count;
        ErrorCode err = readULEB(uc(), count);
        if (err != ErrorCode::Ok) return err;
        if (count > uc().remaining()) return ErrorCode::Truncated;
        const uint64_t firstIndex = program_.version >= 5 ? 0 : 1;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t rawIdx;
            if (checkedAdd(firstIndex, i, rawIdx))
                return ErrorCode::ArithmeticOverflow;
            err = parsePathEntry(descriptors, isFile, rawIdx);
            if (err != ErrorCode::Ok) return err;
        }
        return ErrorCode::Ok;
    }

    // Legacy (v2-v4) include-directory table: NUL terminated strings,
    // terminated by an empty string.
    ErrorCode parseLegacyDirectories() {
        for (uint64_t index = 1;; ++index) {
            std::string_view path;
            if (!uc().readCString(path)) return ErrorCode::Truncated;
            if (path.empty()) return ErrorCode::Ok;
            DirEntry entry{path, index};
            ErrorCode err =
                pushBudgeted(program_.directories, entry, scratchBudget_);
            if (err != ErrorCode::Ok) return err;
        }
    }

    // Legacy file-name table: name, dir index (ULEB), time (ULEB), size
    // (ULEB); terminated by an empty name.
    ErrorCode parseLegacyFiles() {
        for (uint64_t index = 1;; ++index) {
            std::string_view name;
            if (!uc().readCString(name)) return ErrorCode::Truncated;
            if (name.empty()) return ErrorCode::Ok;
            FileEntry entry;
            entry.name = name;
            entry.rawIdx = index;
            ErrorCode err = readULEB(uc(), entry.rawDirIdx);
            if (err != ErrorCode::Ok) return err;
            err = readULEB(uc(), entry.mtime);
            if (err != ErrorCode::Ok) return err;
            err = readULEB(uc(), entry.size);
            if (err != ErrorCode::Ok) return err;
            if (entry.rawDirIdx != 0) {
                if (entry.rawDirIdx > program_.directories.size())
                    return ErrorCode::IndexOutOfRange;
                entry.dir =
                    program_.directories[static_cast<size_t>(entry.rawDirIdx - 1)]
                        .path;
            }
            err = pushBudgeted(program_.files, entry, scratchBudget_);
            if (err != ErrorCode::Ok) return err;
        }
    }

    ErrorCode parseHeader() {
        Cursor& cursor = uc();
        uint16_t version;
        if (!cursor.readU16(version)) return ErrorCode::Truncated;
        program_.version = version;
        if (version < 2 || version > 5) return ErrorCode::UnsupportedVersion;
        isVersion5_ = version >= 5;

        if (version >= 5) {
            uint8_t addressSize;
            if (!cursor.readByte(addressSize)) return ErrorCode::Truncated;
            if (addressSize != 1 && addressSize != 2 && addressSize != 4 &&
                addressSize != 8)
                return ErrorCode::BadAddressSize;
            program_.addressSize = addressSize;
            uint8_t segmentSize;
            if (!cursor.readByte(segmentSize)) return ErrorCode::Truncated;
            if (segmentSize > 8) return ErrorCode::BadSegmentSize;
            program_.segmentSelectorSize = segmentSize;
            uint32_t headerLength;
            if (!cursor.readU32(headerLength)) return ErrorCode::Truncated;
            uint64_t end;
            if (checkedAdd(static_cast<uint64_t>(cursor.tell()),
                           headerLength, end) ||
                end > cursor.span().size())
                return ErrorCode::BadUnitLength;
            headerEnd_ = static_cast<size_t>(end);
        } else {
            uint32_t headerLength;
            if (!cursor.readU32(headerLength)) return ErrorCode::Truncated;
            // header_length counts bytes after this field, up to the program.
            uint64_t end;
            if (checkedAdd(static_cast<uint64_t>(cursor.tell()),
                           headerLength, end) ||
                end > cursor.span().size())
                return ErrorCode::BadUnitLength;
            headerEnd_ = static_cast<size_t>(end);
            program_.addressSize = 8;  // used only for DW_LNE_set_address
        }

        uint8_t minInsnLength;
        if (!cursor.readByte(minInsnLength)) return ErrorCode::Truncated;
        program_.minInstructionLength = minInsnLength;
        if (version >= 4) {
            uint8_t maxOps;
            if (!cursor.readByte(maxOps)) return ErrorCode::Truncated;
            if (maxOps == 0) return ErrorCode::BadRange;
            program_.maximumOperationsPerInstruction = maxOps;
        } else {
            program_.maximumOperationsPerInstruction = 1;
        }
        uint8_t defaultStmt;
        if (!cursor.readByte(defaultStmt)) return ErrorCode::Truncated;
        program_.defaultIsStatement = defaultStmt != 0;
        int8_t lineBase;
        uint8_t rawLineBase;
        if (!cursor.readByte(rawLineBase)) return ErrorCode::Truncated;
        lineBase = static_cast<int8_t>(rawLineBase);
        program_.lineBase = lineBase;
        uint8_t lineRange;
        if (!cursor.readByte(lineRange)) return ErrorCode::Truncated;
        if (lineRange == 0) return ErrorCode::BadRange;
        program_.lineRange = lineRange;
        uint8_t opcodeBase;
        if (!cursor.readByte(opcodeBase)) return ErrorCode::Truncated;
        if (opcodeBase == 0) return ErrorCode::BadOpcodeBase;
        program_.opcodeBase = opcodeBase;

        // opcode_base - 1 standard-opcode operand counts.
        const size_t standardCount = opcodeBase - 1;
        if (standardCount > cursor.remaining()) return ErrorCode::Truncated;
        for (size_t i = 0; i < standardCount; ++i) {
            uint8_t count;
            if (!cursor.readByte(count)) return ErrorCode::Truncated;
            if (scratchBudget_.charge(sizeof(uint8_t)) != ErrorCode::Ok)
                return ErrorCode::MemoryBudgetExceeded;
            standardLengths_.push_back(count);
        }

        if (version >= 5) {
            ErrorCode err = parseDescriptors(dirDescriptors_);
            if (err != ErrorCode::Ok) return err;
            err = parsePathTable(dirDescriptors_, /*isFile=*/false);
            if (err != ErrorCode::Ok) return err;
            err = parseDescriptors(fileDescriptors_);
            if (err != ErrorCode::Ok) return err;
            err = parsePathTable(fileDescriptors_, /*isFile=*/true);
            if (err != ErrorCode::Ok) return err;
        } else {
            ErrorCode err = parseLegacyDirectories();
            if (err != ErrorCode::Ok) return err;
            err = parseLegacyFiles();
            if (err != ErrorCode::Ok) return err;
        }
        // The header tables must end exactly where header_length predicted.
        if (cursor.tell() != headerEnd_) return ErrorCode::BadUnitLength;
        return ErrorCode::Ok;
    }

    struct Registers {
        uint64_t address = 0;
        uint64_t file = 0;
        uint64_t line = 1;
        uint64_t column = 0;
        uint64_t isa = 0;
        uint64_t discriminator = 0;
        uint64_t view = 0;
        uint16_t opIndex = 0;
        bool endSequence = false;
        bool basicBlock = false;
        bool prologueEnd = false;
        bool epilogueBegin = false;
        bool isStatement = false;
    };

    void resetRegisters(Registers& regs) const noexcept {
        const bool keepView = program_.version >= 5;
        const uint64_t view = regs.view;
        regs = Registers{};
        regs.isStatement = program_.defaultIsStatement;
        // DWARF v2-v4 start each sequence with file register 1; v5 uses 0.
        regs.file = program_.version >= 5 ? 0 : 1;
        regs.line = 1;
        if (keepView) regs.view = view;
    }

    ErrorCode checkedFileIndex(uint64_t index) const noexcept {
        if (isVersion5_) {
            if (index >= program_.files.size())
                return ErrorCode::IndexOutOfRange;
        } else {
            if (index == 0 || index > program_.files.size())
                return ErrorCode::IndexOutOfRange;
        }
        return ErrorCode::Ok;
    }

    const FileEntry* fileAt(uint64_t index) const noexcept {
        const size_t slot =
            program_.version >= 5 ? static_cast<size_t>(index)
                                  : static_cast<size_t>(index - 1);
        return &program_.files[slot];
    }

    ErrorCode advancePc(Registers& regs, uint64_t operationAdvance) {
        uint64_t opsPerInsn = program_.maximumOperationsPerInstruction;
        uint64_t minLen = program_.minInstructionLength;
        uint64_t sum;
        if (checkedAdd(regs.opIndex, operationAdvance, sum))
            return ErrorCode::ArithmeticOverflow;
        uint64_t addressAdvance = sum / opsPerInsn;
        uint64_t newOpIndex = sum % opsPerInsn;
        uint64_t scaled;
        if (checkedMul(addressAdvance, minLen, scaled))
            return ErrorCode::ArithmeticOverflow;
        uint64_t newAddress;
        if (checkedAdd(regs.address, scaled, newAddress))
            return ErrorCode::ArithmeticOverflow;
        if (newOpIndex > std::numeric_limits<uint16_t>::max())
            return ErrorCode::ArithmeticOverflow;
        regs.address = newAddress;
        regs.opIndex = static_cast<uint16_t>(newOpIndex);
        return ErrorCode::Ok;
    }

    ErrorCode emitRow(Registers& regs) {
        ErrorCode err = checkedFileIndex(regs.file);
        if (err != ErrorCode::Ok) return err;
        if (regs.line > std::numeric_limits<uint32_t>::max() ||
            regs.column > std::numeric_limits<uint32_t>::max() ||
            regs.isa > std::numeric_limits<uint32_t>::max() ||
            regs.discriminator > std::numeric_limits<uint32_t>::max())
            return ErrorCode::ArithmeticOverflow;
        LineRow row;
        row.address = regs.address;
        row.fileIndex = regs.file;
        row.line = static_cast<uint32_t>(regs.line);
        row.column = static_cast<uint32_t>(regs.column);
        row.isa = static_cast<uint32_t>(regs.isa);
        row.discriminator = static_cast<uint32_t>(regs.discriminator);
        row.view = regs.view;
        row.opIndex = regs.opIndex;
        row.endSequence = regs.endSequence;
        row.basicBlock = regs.basicBlock;
        row.prologueEnd = regs.prologueEnd;
        row.epilogueBegin = regs.epilogueBegin;
        row.isStatement = regs.isStatement;
        err = pushBudgeted(program_.rows, row, rowBudget_);
        if (err != ErrorCode::Ok) return err;
        regs.basicBlock = false;
        regs.prologueEnd = false;
        regs.epilogueBegin = false;
        regs.discriminator = 0;
        if (regs.endSequence) resetRegisters(regs);
        return ErrorCode::Ok;
    }

    ErrorCode runSpecialOpcode(Registers& regs, uint8_t opcode) {
        const uint32_t opcodeBase = program_.opcodeBase;
        const uint32_t lineRange = program_.lineRange;
        const uint32_t adjusted = opcode - opcodeBase;
        const uint64_t operationAdvance = adjusted / lineRange;
        ErrorCode err = advancePc(regs, operationAdvance);
        if (err != ErrorCode::Ok) return err;
        const int64_t lineIncrement =
            static_cast<int64_t>(program_.lineBase) +
            static_cast<int64_t>(adjusted % lineRange);
        uint64_t nextLine;
        if (!checkedLineAdvance(regs.line, lineIncrement, nextLine))
            return ErrorCode::ArithmeticOverflow;
        regs.line = nextLine;
        return emitRow(regs);
    }

    ErrorCode runStandardOpcode(Registers& regs, uint8_t opcode) {
        Cursor& cursor = uc();
        const uint8_t index = opcode - 1;
        const uint8_t operandCount = standardLengths_[index];
        uint64_t operand = 0;
        int64_t signedOperand = 0;

        auto takeOperand = [&](bool signed_) -> ErrorCode {
            if (signed_) {
                ErrorCode err = readSLEB(cursor, signedOperand);
                if (err != ErrorCode::Ok) return err;
                operand = static_cast<uint64_t>(signedOperand);
            } else {
                ErrorCode err = readULEB(cursor, operand);
                if (err != ErrorCode::Ok) return err;
            }
            return ErrorCode::Ok;
        };

        switch (opcode) {
        case 1:  // DW_LNS_copy
            return emitRow(regs);
        case 2:  // DW_LNS_advance_pc
            if (ErrorCode err = takeOperand(false); err != ErrorCode::Ok)
                return err;
            return advancePc(regs, operand);
        case 3: {  // DW_LNS_advance_line
            if (ErrorCode err = takeOperand(true); err != ErrorCode::Ok)
                return err;
            uint64_t next;
            if (!checkedLineAdvance(regs.line, signedOperand, next))
                return ErrorCode::ArithmeticOverflow;
            regs.line = next;
            return ErrorCode::Ok;
        }
        case 4:  // DW_LNS_set_file
            if (ErrorCode err = takeOperand(false); err != ErrorCode::Ok)
                return err;
            if (ErrorCode err = checkedFileIndex(operand);
                err != ErrorCode::Ok)
                return err;
            regs.file = operand;
            return ErrorCode::Ok;
        case 5:  // DW_LNS_set_column
            if (ErrorCode err = takeOperand(false); err != ErrorCode::Ok)
                return err;
            if (operand > std::numeric_limits<uint32_t>::max())
                return ErrorCode::ArithmeticOverflow;
            regs.column = operand;
            return ErrorCode::Ok;
        case 6:  // DW_LNS_negate_stmt
            regs.isStatement = !regs.isStatement;
            return ErrorCode::Ok;
        case 7:  // DW_LNS_set_basic_block
            regs.basicBlock = true;
            return ErrorCode::Ok;
        case 8: {  // DW_LNS_const_add_pc
            const uint32_t adjusted =
                255u - static_cast<uint32_t>(program_.opcodeBase);
            return advancePc(regs, adjusted / program_.lineRange);
        }
        case 9: {  // DW_LNS_fixed_advance_pc
            uint16_t fixed;
            if (!cursor.readU16(fixed)) return ErrorCode::Truncated;
            uint64_t next;
            if (checkedAdd(regs.address, fixed, next))
                return ErrorCode::ArithmeticOverflow;
            regs.address = next;
            regs.opIndex = 0;
            return ErrorCode::Ok;
        }
        case 10:  // DW_LNS_set_prologue_end
            regs.prologueEnd = true;
            return ErrorCode::Ok;
        case 11:  // DW_LNS_set_epilogue_begin
            regs.epilogueBegin = true;
            return ErrorCode::Ok;
        case 12:  // DW_LNS_set_isa
            if (ErrorCode err = takeOperand(false); err != ErrorCode::Ok)
                return err;
            if (operand > std::numeric_limits<uint32_t>::max())
                return ErrorCode::ArithmeticOverflow;
            regs.isa = operand;
            return ErrorCode::Ok;
        case 13:  // DW_LNS_add_view (DWARF v5)
            if (regs.view == std::numeric_limits<uint64_t>::max())
                return ErrorCode::ArithmeticOverflow;
            ++regs.view;
            return ErrorCode::Ok;
        default:
            break;
        }

        // Unknown standard opcode: consume its declared ULEB operands.
        for (uint8_t i = 0; i < operandCount; ++i) {
            ErrorCode err = takeOperand(false);
            if (err != ErrorCode::Ok) return err;
        }
        return ErrorCode::Ok;
    }

    ErrorCode runExtendedOpcode(Registers& regs) {
        Cursor& cursor = uc();
        uint64_t length;
        ErrorCode err = readULEB(cursor, length);
        if (err != ErrorCode::Ok) return err;
        if (length == 0) return ErrorCode::BadExtendedOpcode;
        if (length > cursor.remaining()) return ErrorCode::Truncated;
        const size_t payloadEnd = cursor.tell() + static_cast<size_t>(length);
        uint8_t subOpcode;
        if (!cursor.readByte(subOpcode)) return ErrorCode::Truncated;

        switch (subOpcode) {
        case 1: {  // DW_LNE_end_sequence
            regs.endSequence = true;
            err = emitRow(regs);
            if (err != ErrorCode::Ok) return err;
            break;
        }
        case 2: {  // DW_LNE_set_address
            if (program_.version >= 5 &&
                program_.segmentSelectorSize != 0) {
                uint64_t ignored;
                if (!cursor.readFixed(program_.segmentSelectorSize, ignored))
                    return ErrorCode::Truncated;
            }
            uint64_t address;
            if (!cursor.readFixed(program_.addressSize, address))
                return ErrorCode::Truncated;
            regs.address = address;
            regs.opIndex = 0;
            break;
        }
        case 3: {  // DW_LNE_define_file (legacy layout)
            std::string_view name;
            if (!cursor.readCString(name)) return ErrorCode::Truncated;
            uint64_t dirIndex, mtime, size;
            err = readULEB(cursor, dirIndex);
            if (err != ErrorCode::Ok) return err;
            err = readULEB(cursor, mtime);
            if (err != ErrorCode::Ok) return err;
            err = readULEB(cursor, size);
            if (err != ErrorCode::Ok) return err;
            FileEntry entry;
            entry.name = name;
            entry.rawDirIdx = dirIndex;
            entry.mtime = mtime;
            entry.size = size;
            if (program_.files.size() ==
                std::numeric_limits<uint64_t>::max())
                return ErrorCode::ArithmeticOverflow;
            entry.rawIdx =
                static_cast<uint64_t>(program_.files.size()) + 1;
            if (dirIndex != 0) {
                if (dirIndex > program_.directories.size())
                    return ErrorCode::IndexOutOfRange;
                entry.dir =
                    program_.directories[static_cast<size_t>(dirIndex - 1)]
                        .path;
            }
            err = pushBudgeted(program_.files, entry, scratchBudget_);
            if (err != ErrorCode::Ok) return err;
            break;
        }
        case 4: {  // DW_LNE_set_discriminator
            uint64_t value;
            err = readULEB(cursor, value);
            if (err != ErrorCode::Ok) return err;
            if (value > std::numeric_limits<uint32_t>::max())
                return ErrorCode::ArithmeticOverflow;
            regs.discriminator = value;
            break;
        }
        case 5:  // DW_LNE_lo_user .. DW_LNE_hi_user and future opcodes:
        default:
            // Skip the declared payload; the length bound keeps this bounded.
            break;
        }

        if (cursor.tell() > payloadEnd) return ErrorCode::Truncated;
        if (!cursor.skip(payloadEnd - cursor.tell()))
            return ErrorCode::Truncated;
        return ErrorCode::Ok;
    }

    ErrorCode executeProgram(size_t unitBegin, size_t unitEnd) {
        Registers regs;
        resetRegisters(regs);
        // Reserve up to the smaller of the row-budget capacity and the
        // program byte length (one row needs at least one opcode byte), so a
        // small valid program stays cheap while huge programs still avoid
        // repeated reallocation. The budget itself is only charged when the
        // vector actually grows inside pushBudgeted.
        const size_t budgetRows = rowBudget_.cap / sizeof(LineRow);
        const size_t programBytes = unitEnd - unitBegin;
        const size_t reserveRows = std::min(budgetRows, programBytes);
        if (reserveRows > program_.rows.capacity())
            program_.rows.reserve(reserveRows);

        Cursor& cursor = uc();
        while (!cursor.eof()) {
            uint8_t opcode;
            if (!cursor.readByte(opcode)) return ErrorCode::Truncated;
            ErrorCode err;
            if (opcode == 0) {
                err = runExtendedOpcode(regs);
            } else if (opcode < program_.opcodeBase) {
                err = runStandardOpcode(regs, opcode);
            } else {
                err = runSpecialOpcode(regs, opcode);
            }
            if (err != ErrorCode::Ok) return err;
        }
        if (options_.strictTrailingBytes &&
            cursor.tell() != unitEnd - unitBegin)
            return ErrorCode::TrailingBytes;
        return ErrorCode::Ok;
    }

    ErrorCode finalize() {
        // File table may have grown via DW_LNE_define_file; resolve pointers
        // now that no further reallocation can happen. In the same pass size
        // the address index so the hot decode loop stays allocation-free.
        size_t liveCount = 0;
        for (LineRow& row : program_.rows) {
            ErrorCode err = checkedFileIndex(row.fileIndex);
            if (err != ErrorCode::Ok) return err;
            row.file = fileAt(row.fileIndex);
            if (!row.endSequence) ++liveCount;
        }
        if (rowBudget_.growCapacity<uint32_t>(0, liveCount) !=
            ErrorCode::Ok)
            return ErrorCode::MemoryBudgetExceeded;
        program_.addressIndex.reserve(liveCount);
        // Rows are emitted in program order, which is normally already
        // address-sorted. Build the index linearly and only pay for a sort
        // when a program actually emits out-of-order addresses.
        bool sorted = true;
        if (program_.rows.size() >
            static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
            return ErrorCode::ArithmeticOverflow;
        for (uint32_t i = 0; i < program_.rows.size(); ++i) {
            const LineRow& row = program_.rows[i];
            if (row.endSequence) continue;
            if (!program_.addressIndex.empty() &&
                row.address <
                    program_.rows[program_.addressIndex.back()].address)
                sorted = false;
            program_.addressIndex.push_back(i);
        }
        if (!sorted)
            std::sort(program_.addressIndex.begin(),
                      program_.addressIndex.end(),
                      [this](uint32_t a, uint32_t b) {
                          const LineRow& ra = program_.rows[a];
                          const LineRow& rb = program_.rows[b];
                          if (ra.address != rb.address)
                              return ra.address < rb.address;
                          return ra.line < rb.line;
                      });
        return ErrorCode::Ok;
    }

};

}  // namespace

const char* errorMessage(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::Ok:
        return "ok";
    case ErrorCode::Truncated:
        return "truncated debug_line data";
    case ErrorCode::UnsupportedVersion:
        return "unsupported DWARF line program version";
    case ErrorCode::UnsupportedDwarf:
        return "unsupported DWARF format (e.g. DWARF64 unit)";
    case ErrorCode::UnsupportedForm:
        return "DWARF form cannot be resolved from .debug_line alone";
    case ErrorCode::LebTooLong:
        return "LEB128 sequence exceeds the 10-byte limit";
    case ErrorCode::LebOverflow:
        return "LEB128 value overflows the target integer";
    case ErrorCode::ArithmeticOverflow:
        return "arithmetic overflow while evaluating line program";
    case ErrorCode::BadOpcodeBase:
        return "opcode_base is zero";
    case ErrorCode::BadRange:
        return "line_range or maximum_operations_per_instruction is zero";
    case ErrorCode::IndexOutOfRange:
        return "file/directory index outside the parsed tables";
    case ErrorCode::BadExtendedOpcode:
        return "extended opcode with zero or invalid length";
    case ErrorCode::BadAddressSize:
        return "address_size must be one of 1, 2, 4 or 8";
    case ErrorCode::BadSegmentSize:
        return "segment_selector_size greater than 8";
    case ErrorCode::BadUnitLength:
        return "unit_length does not bracket a complete program";
    case ErrorCode::StrOffsetOutOfRange:
        return "string reference points outside its string section";
    case ErrorCode::MemoryBudgetExceeded:
        return "decoder memory budget exceeded";
    case ErrorCode::TrailingBytes:
        return "bytes remain after the declared line program";
    case ErrorCode::EmptySection:
        return "empty .debug_line section";
    }
    return "unknown dwarfline error";
}

const LineRow* LineProgram::find(uint64_t address) const noexcept {
    if (addressIndex.empty()) return nullptr;
    auto it = std::upper_bound(
        addressIndex.begin(), addressIndex.end(), address,
        [this](uint64_t value, uint32_t idx) {
            return value < rows[idx].address;
        });
    if (it == addressIndex.begin()) return nullptr;
    --it;
    const LineRow* candidate = &rows[*it];
    if (candidate->address > address) return nullptr;
    return candidate;
}

const LineRow* DecodedSection::find(uint64_t address) const noexcept {
    if (flatRows.empty()) return nullptr;
    auto it = std::upper_bound(
        flatRows.begin(), flatRows.end(), address,
        [](uint64_t value, const LineRow* row) {
            return value < row->address;
        });
    if (it == flatRows.begin()) return nullptr;
    --it;
    const LineRow* candidate = *it;
    return candidate->address <= address ? candidate : nullptr;
}

Result<LineProgram> decodeLineProgram(Bytes unit,
                                      const DecodeOptions& options) {
    if (unit.empty()) return ErrorCode::EmptySection;
    LineProgram program;
    Decoder decoder(program, options);
    ErrorCode error = decoder.decode(unit, 0);
    if (error != ErrorCode::Ok) return error;
    return program;
}

Result<DecodedSection> decodeLineSection(Bytes section,
                                         const DecodeOptions& options) {
    if (section.empty()) return ErrorCode::EmptySection;
    DecodedSection decoded;
    size_t offset = 0;
    while (offset < section.size()) {
        LineProgram program;
        Decoder decoder(program, options);
        ErrorCode error = decoder.decode(section, offset);
        if (error != ErrorCode::Ok) return error;
        if (program.programEnd <= offset) return ErrorCode::BadUnitLength;
        offset = static_cast<size_t>(program.programEnd);
        decoded.programs.push_back(std::move(program));
    }
    for (const LineProgram& program : decoded.programs)
        for (uint32_t idx : program.addressIndex)
            decoded.flatRows.push_back(&program.rows[idx]);
    std::sort(decoded.flatRows.begin(), decoded.flatRows.end(),
              [](const LineRow* a, const LineRow* b) {
                  if (a->address != b->address)
                      return a->address < b->address;
                  return a->line < b->line;
              });
    return decoded;
}

}  // namespace dwarfline
