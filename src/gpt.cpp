#include "gpt/gpt.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <utility>

namespace gpt {

namespace {

uint16_t loadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) |
                                 (static_cast<uint32_t>(p[1]) << 8));
}

uint32_t loadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(static_cast<uint32_t>(p[0]) |
                                 (static_cast<uint32_t>(p[1]) << 8) |
                                 (static_cast<uint32_t>(p[2]) << 16) |
                                 (static_cast<uint32_t>(p[3]) << 24));
}

uint64_t loadLe64(const uint8_t* p) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(p[i]) << (8 * i);
    }
    return value;
}

void storeLe16(uint8_t* p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value & 0x00FFU);
    p[1] = static_cast<uint8_t>((value >> 8) & 0x00FFU);
}

void storeLe32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value & 0x000000FFU);
    p[1] = static_cast<uint8_t>((value >> 8) & 0x000000FFU);
    p[2] = static_cast<uint8_t>((value >> 16) & 0x000000FFU);
    p[3] = static_cast<uint8_t>((value >> 24) & 0x000000FFU);
}

void storeLe64(uint8_t* p, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((value >> (8 * i)) & 0xFFU);
    }
}

int hexNibbleValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

uint8_t hexPairByte(const char* p) {
    const int high = hexNibbleValue(p[0]);
    const int low = hexNibbleValue(p[1]);
    return static_cast<uint8_t>((high << 4) | low);
}

void appendUtf8Codepoint(std::string& output, uint32_t codepoint) {
    auto pushByte = [&output](uint32_t value) {
        output.push_back(static_cast<char>(static_cast<uint8_t>(value)));
    };
    if (codepoint < 0x80U) {
        pushByte(codepoint);
    } else if (codepoint < 0x800U) {
        pushByte(0xC0U | (codepoint >> 6));
        pushByte(0x80U | (codepoint & 0x3FU));
    } else if (codepoint < 0x10000U) {
        pushByte(0xE0U | (codepoint >> 12));
        pushByte(0x80U | ((codepoint >> 6) & 0x3FU));
        pushByte(0x80U | (codepoint & 0x3FU));
    } else {
        pushByte(0xF0U | (codepoint >> 18));
        pushByte(0x80U | ((codepoint >> 12) & 0x3FU));
        pushByte(0x80U | ((codepoint >> 6) & 0x3FU));
        pushByte(0x80U | (codepoint & 0x3FU));
    }
}

bool sectorSizeSupported(uint32_t sectorSize) {
    return sectorSize >= kMbrSectorSize && isPowerOfTwo(sectorSize);
}

constexpr uint64_t kNoLba = std::numeric_limits<uint64_t>::max();

struct ProbedSide {
    bool readable = false;
    uint64_t locatedLba = 0;
    GptHeaderRaw header;
    bool signatureOk = false;
    bool headerDecoded = false;
    bool headerCrcOk = false;
    bool selfLbaOk = false;
    bool paramsOk = false;
    std::vector<uint8_t> entryArray;
    bool entryCrcOk = false;
    std::vector<PartitionEntry> entries;
    bool semanticOk = false;
    std::string semanticError;

    bool fullyValid() const {
        return readable && signatureOk && headerDecoded && headerCrcOk && selfLbaOk &&
               paramsOk && entryCrcOk && semanticOk;
    }
};

bool headerParametersSane(const GptHeaderRaw& header, uint64_t totalSectors,
                          uint32_t sectorSize, std::string& reason) {
    if (header.revision != kGptRevision1_0) {
        reason = "unsupported GPT revision";
        return false;
    }
    if (header.headerSize < kGptHeaderSize || uint64_t(header.headerSize) > uint64_t(sectorSize)) {
        reason = "HeaderSize is out of range";
        return false;
    }
    if (header.numberOfPartitionEntries < kDefaultNumberOfEntries) {
        reason = "NumberOfPartitionEntries must be at least 128";
        return false;
    }
    if (header.sizeOfPartitionEntry < kPartitionEntrySize ||
        !isPowerOfTwo(header.sizeOfPartitionEntry)) {
        reason = "SizeOfPartitionEntry must be >= 128 and a power of two";
        return false;
    }
    const uint64_t arrayBytes =
        uint64_t(header.numberOfPartitionEntries) * uint64_t(header.sizeOfPartitionEntry);
    if (arrayBytes > kMaxEntryArrayBytes) {
        reason = "partition entry array is unreasonably large";
        return false;
    }
    const uint64_t arraySectors = ceilDiv(arrayBytes, uint64_t(sectorSize));
    if (header.myLba >= totalSectors || header.alternateLba >= totalSectors) {
        reason = "header LBA points outside the device";
        return false;
    }
    if (header.firstUsableLba < 2U || header.firstUsableLba > header.lastUsableLba) {
        reason = "FirstUsableLBA/LastUsableLBA ordering invalid";
        return false;
    }
    if (header.lastUsableLba >= totalSectors) {
        reason = "LastUsableLBA points outside the device";
        return false;
    }
    if (header.partitionEntryLba >= totalSectors ||
        header.partitionEntryLba + arraySectors > totalSectors) {
        reason = "partition entry array region extends beyond the device";
        return false;
    }
    return true;
}

ProbedSide probeSide(BlockDevice& device, uint32_t sectorSize, uint64_t headerLba,
                     uint64_t totalSectors) {
    ProbedSide side;
    side.locatedLba = headerLba;
    if (headerLba >= totalSectors) {
        return side;
    }
    try {
        std::vector<uint8_t> sector(static_cast<std::size_t>(sectorSize), 0);
        device.readAt(headerLba * uint64_t(sectorSize), sector.data(), sector.size());
        side.readable = true;
        side.signatureOk = gptSignaturePresent(sector.data(), sector.size());
        if (!side.signatureOk) {
            return side;
        }
        side.headerDecoded = decodeGptHeader(sector.data(), sector.size(), side.header);
        if (!side.headerDecoded) {
            return side;
        }
        side.headerCrcOk = headerCrcMatches(sector.data(), sector.size(), side.header);
        side.selfLbaOk = (side.header.myLba == headerLba);
        std::string reason;
        side.paramsOk = headerParametersSane(side.header, totalSectors, sectorSize, reason);
        if (!side.paramsOk) {
            return side;
        }
        const uint64_t arrayBytes =
            uint64_t(side.header.numberOfPartitionEntries) *
            uint64_t(side.header.sizeOfPartitionEntry);
        side.entryArray.resize(static_cast<std::size_t>(arrayBytes));
        device.readAt(side.header.partitionEntryLba * uint64_t(sectorSize),
                      side.entryArray.data(), side.entryArray.size());
        const uint32_t computedCrc = crc32Ieee(side.entryArray.data(), side.entryArray.size());
        side.entryCrcOk = (computedCrc == side.header.partitionEntryArrayCrc32);
        if (!side.entryCrcOk) {
            return side;
        }
        const uint32_t entrySize = side.header.sizeOfPartitionEntry;
        for (uint32_t i = 0; i < side.header.numberOfPartitionEntries; ++i) {
            const uint8_t* record =
                side.entryArray.data() + static_cast<std::size_t>(i) * entrySize;
            PartitionEntry entry;
            if (!decodePartitionEntry(record, entrySize, entry)) {
                break;
            }
            if (entry.isUsed()) {
                side.entries.push_back(std::move(entry));
            }
        }
        side.semanticOk = validatePartitionRanges(side.entries,
                                                   side.header.firstUsableLba,
                                                   side.header.lastUsableLba,
                                                   &side.semanticError);
    } catch (const std::exception&) {
    }
    return side;
}

void writeProtectiveMbr(BlockDevice& device, uint64_t totalSectors) {
    const std::array<uint8_t, kMbrSectorSize> mbr = encodeProtectiveMbr(totalSectors);
    device.writeAt(0, mbr.data(), mbr.size());
    device.flush();
}

} // namespace

uint32_t crc32Ieee(const void* data, std::size_t size) {
    static const std::array<uint32_t, 256> table = []() {
        std::array<uint32_t, 256> generated{};
        for (uint32_t i = 0; i < 256U; ++i) {
            uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                if ((value & 1U) != 0U) {
                    value = 0xEDB88320U ^ (value >> 1);
                } else {
                    value >>= 1;
                }
            }
            generated[i] = value;
        }
        return generated;
    }();

    const auto* bytes = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t i = 0; i < size; ++i) {
        const uint32_t index = (crc ^ static_cast<uint32_t>(bytes[i])) & 0xFFU;
        crc = table[static_cast<std::size_t>(index)] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFU;
}

bool isPowerOfTwo(uint32_t value) {
    return value != 0U && (value & (value - 1U)) == 0U;
}

uint64_t ceilDiv(uint64_t numerator, uint64_t denominator) {
    if (denominator == 0) {
        throw GptError("division by zero in sector arithmetic");
    }
    return numerator / denominator + (numerator % denominator != 0U ? 1ULL : 0ULL);
}

uint64_t alignUpLba(uint64_t lba, uint64_t alignmentSectors) {
    if (alignmentSectors == 0) {
        return lba;
    }
    const uint64_t remainder = lba % alignmentSectors;
    if (remainder == 0) {
        return lba;
    }
    return lba + (alignmentSectors - remainder);
}

bool Guid::isZero() const noexcept {
    for (uint8_t byte : wire) {
        if (byte != 0U) {
            return false;
        }
    }
    return true;
}

std::string Guid::toString() const {
    const unsigned data1 = static_cast<unsigned>(loadLe32(wire.data()));
    const unsigned data2 = static_cast<unsigned>(loadLe16(wire.data() + 4));
    const unsigned data3 = static_cast<unsigned>(loadLe16(wire.data() + 6));
    char buffer[40];
    const int written = std::snprintf(
        buffer, sizeof(buffer),
        "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        data1, data2, data3,
        static_cast<unsigned>(wire[8]), static_cast<unsigned>(wire[9]),
        static_cast<unsigned>(wire[10]), static_cast<unsigned>(wire[11]),
        static_cast<unsigned>(wire[12]), static_cast<unsigned>(wire[13]),
        static_cast<unsigned>(wire[14]), static_cast<unsigned>(wire[15]));
    if (written <= 0) {
        throw GptError("failed to format GUID");
    }
    return std::string(buffer, static_cast<std::size_t>(written));
}

Guid Guid::parse(const std::string& text) {
    std::string value = text;
    while (!value.empty() &&
           std::isspace(static_cast<unsigned char>(value.front())) != 0) {
        value.erase(value.begin());
    }
    while (!value.empty() &&
           std::isspace(static_cast<unsigned char>(value.back())) != 0) {
        value.pop_back();
    }
    if (value.size() >= 9U) {
        std::string prefix = value.substr(0, 9);
        for (char& c : prefix) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (prefix == "urn:uuid:") {
            value.erase(0, 9);
        }
    }
    if (!value.empty() && value.front() == '{') {
        if (value.back() != '}') {
            throw GptError("malformed GUID string (unmatched brace): " + text);
        }
        value.erase(value.begin());
        value.pop_back();
    }

    std::array<std::string, 5> groups{};
    std::size_t start = 0;
    int groupIndex = 0;
    for (std::size_t i = 0; i <= value.size(); ++i) {
        if (i == value.size() || value[i] == '-') {
            if (groupIndex >= 5) {
                throw GptError("malformed GUID string (too many groups): " + text);
            }
            groups[static_cast<std::size_t>(groupIndex)] = value.substr(start, i - start);
            ++groupIndex;
            start = i + 1;
        }
    }
    if (groupIndex != 5) {
        throw GptError("malformed GUID string (expected 5 groups): " + text);
    }

    static const std::array<std::size_t, 5> expectedLengths = {8, 4, 4, 4, 12};
    for (int i = 0; i < 5; ++i) {
        if (groups[static_cast<std::size_t>(i)].size() != expectedLengths[static_cast<std::size_t>(i)]) {
            throw GptError("malformed GUID string (bad group length): " + text);
        }
        for (char c : groups[static_cast<std::size_t>(i)]) {
            if (hexNibbleValue(c) < 0) {
                throw GptError("malformed GUID string (non-hexadecimal): " + text);
            }
        }
    }

    Guid result;
    uint32_t data1 = 0;
    for (char c : groups[0]) {
        data1 = (data1 << 4) | static_cast<uint32_t>(hexNibbleValue(c));
    }
    uint16_t data2 = 0;
    for (char c : groups[1]) {
        data2 = static_cast<uint16_t>((static_cast<uint32_t>(data2) << 4) |
                                      static_cast<uint32_t>(hexNibbleValue(c)));
    }
    uint16_t data3 = 0;
    for (char c : groups[2]) {
        data3 = static_cast<uint16_t>((static_cast<uint32_t>(data3) << 4) |
                                      static_cast<uint32_t>(hexNibbleValue(c)));
    }
    storeLe32(result.wire.data(), data1);
    storeLe16(result.wire.data() + 4, data2);
    storeLe16(result.wire.data() + 6, data3);
    result.wire[8] = hexPairByte(groups[3].data());
    result.wire[9] = hexPairByte(groups[3].data() + 2);
    for (int i = 0; i < 6; ++i) {
        result.wire[10 + i] = hexPairByte(groups[4].data() + 2 * i);
    }
    return result;
}

Guid Guid::random() {
    static thread_local std::mt19937_64 rng = []() {
        uint64_t seed = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        try {
            std::random_device randomDevice;
            seed ^= (static_cast<uint64_t>(randomDevice()) << 32) ^
                    static_cast<uint64_t>(randomDevice());
        } catch (const std::exception&) {
            seed ^= static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&seed));
        }
        return std::mt19937_64(seed);
    }();

    Guid result;
    for (uint8_t& byte : result.wire) {
        byte = static_cast<uint8_t>(rng() & 0xFFU);
    }
    result.wire[6] = static_cast<uint8_t>((result.wire[6] & 0x0FU) | 0x40U);
    result.wire[8] = static_cast<uint8_t>((result.wire[8] & 0x3FU) | 0x80U);
    return result;
}

Guid Guid::fromWire(const uint8_t* bytes) {
    Guid result;
    std::memcpy(result.wire.data(), bytes, result.wire.size());
    return result;
}

void Guid::toWire(uint8_t* bytes) const {
    std::memcpy(bytes, wire.data(), wire.size());
}

Guid Guid::efiSystemPartition() {
    return Guid::parse("C12A7328-F81F-11D2-BA4B-00A0C93EC93B");
}

Guid Guid::microsoftReservedPartition() {
    return Guid::parse("E3C9E316-0B5C-4608-8C17-9DF0F93B8415");
}

Guid Guid::microsoftBasicData() {
    return Guid::parse("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7");
}

Guid Guid::windowsRecoveryEnvironment() {
    return Guid::parse("DE94BBA4-06D1-4D40-A16A-BFD50179D6AC");
}

Guid Guid::linuxFilesystem() {
    return Guid::parse("0FC63DAF-8483-4772-8E79-3D69D8477DE4");
}

Guid Guid::linuxSwap() {
    return Guid::parse("0657FD6D-A4AB-43C4-84E5-0933C84B4F4F");
}

Guid Guid::linuxLvm() {
    return Guid::parse("E6D6D379-F507-44C2-A23C-238F2A3DF928");
}

Guid Guid::linuxRaid() {
    return Guid::parse("A19D880F-05FC-4D3B-A006-743F0F84911E");
}

std::string knownGuidName(const Guid& guid) {
    if (guid == Guid::efiSystemPartition()) return "EFI System Partition";
    if (guid == Guid::microsoftReservedPartition()) return "Microsoft Reserved Partition";
    if (guid == Guid::microsoftBasicData()) return "Microsoft Basic Data";
    if (guid == Guid::windowsRecoveryEnvironment()) return "Windows Recovery Environment";
    if (guid == Guid::linuxFilesystem()) return "Linux filesystem";
    if (guid == Guid::linuxSwap()) return "Linux swap";
    if (guid == Guid::linuxLvm()) return "Linux LVM";
    if (guid == Guid::linuxRaid()) return "Linux RAID";
    return {};
}

std::string utf16LeToUtf8(const uint8_t* data, std::size_t byteCount) {
    std::string output;
    const std::size_t unitCount = byteCount / 2U;
    for (std::size_t i = 0; i < unitCount; ++i) {
        const uint16_t unit = loadLe16(data + i * 2U);
        if (unit == 0U) {
            break;
        }
        uint32_t codepoint = static_cast<uint32_t>(unit);
        if (unit >= 0xD800U && unit <= 0xDBFFU && i + 1U < unitCount) {
            const uint16_t low = loadLe16(data + (i + 1U) * 2U);
            if (low >= 0xDC00U && low <= 0xDFFFU) {
                codepoint = 0x10000U +
                            ((static_cast<uint32_t>(unit) - 0xD800U) << 10) +
                            (static_cast<uint32_t>(low) - 0xDC00U);
                ++i;
            }
        } else if (unit >= 0xDC00U && unit <= 0xDFFFU) {
            codepoint = 0xFFFDU;
        }
        appendUtf8Codepoint(output, codepoint);
    }
    return output;
}

std::vector<uint8_t> encodePartitionNameUtf16Le(const std::string& utf8Name) {
    std::vector<uint16_t> units;
    std::size_t index = 0;
    while (index < utf8Name.size()) {
        const unsigned char first = static_cast<unsigned char>(utf8Name[index]);
        uint32_t codepoint = 0;
        std::size_t length = 1;
        if (first < 0x80U) {
            codepoint = static_cast<uint32_t>(first);
            length = 1;
        } else if ((first & 0xE0U) == 0xC0U) {
            codepoint = static_cast<uint32_t>(first & 0x1FU);
            length = 2;
        } else if ((first & 0xF0U) == 0xE0U) {
            codepoint = static_cast<uint32_t>(first & 0x0FU);
            length = 3;
        } else if ((first & 0xF8U) == 0xF0U) {
            codepoint = static_cast<uint32_t>(first & 0x07U);
            length = 4;
        } else {
            throw GptError("partition name is not valid UTF-8");
        }
        if (index + length > utf8Name.size()) {
            throw GptError("partition name ends with a truncated UTF-8 sequence");
        }
        for (std::size_t k = 1; k < length; ++k) {
            const unsigned char continuation =
                static_cast<unsigned char>(utf8Name[index + k]);
            if ((continuation & 0xC0U) != 0x80U) {
                throw GptError("partition name contains an invalid UTF-8 continuation byte");
            }
            codepoint = (codepoint << 6) | static_cast<uint32_t>(continuation & 0x3FU);
        }
        if (codepoint > 0x10FFFFU) {
            throw GptError("partition name contains an unsupported Unicode codepoint");
        }
        if (codepoint >= 0x10000U) {
            codepoint -= 0x10000U;
            units.push_back(static_cast<uint16_t>(0xD800U + (codepoint >> 10)));
            units.push_back(static_cast<uint16_t>(0xDC00U + (codepoint & 0x3FFU)));
        } else {
            units.push_back(static_cast<uint16_t>(codepoint));
        }
        index += length;
    }
    if (units.size() > 35U) {
        throw GptError("GPT partition name exceeds 35 UTF-16 code units (72 bytes including NUL)");
    }
    std::vector<uint8_t> encoded(72U, 0);
    for (std::size_t i = 0; i < units.size(); ++i) {
        storeLe16(encoded.data() + i * 2U, units[i]);
    }
    return encoded;
}

bool ProtectiveMbrInfo::validFor(uint64_t totalSectors) const {
    if (!signatureOk || !eeEntryPresent || eeStartLba != 1 || totalSectors < 2U) {
        return false;
    }
    if (eeSizeInLba == kU32Cap) {
        return true;
    }
    return static_cast<uint64_t>(eeSizeInLba) == totalSectors - 1U;
}

std::array<uint8_t, kMbrSectorSize> encodeProtectiveMbr(uint64_t totalSectors) {
    std::array<uint8_t, kMbrSectorSize> mbr{};
    mbr[kMbrSignatureOffset] = kMbrSignatureByte0;
    mbr[kMbrSignatureOffset + 1U] = kMbrSignatureByte1;

    uint8_t* entry = mbr.data() + kMbrPartitionTableOffset;
    entry[0] = 0x00U;
    entry[1] = 0x00U;
    entry[2] = 0x00U;
    entry[3] = 0x00U;
    entry[4] = kProtectiveMbrOsType;
    entry[5] = 0xFEU;
    entry[6] = 0xFFU;
    entry[7] = 0xFFU;
    storeLe32(entry + 8, 1U);
    const uint32_t sizeInLba =
        totalSectors > uint64_t(kU32Cap) ? kU32Cap : static_cast<uint32_t>(totalSectors - 1U);
    storeLe32(entry + 12, sizeInLba);
    return mbr;
}

ProtectiveMbrInfo decodeProtectiveMbr(const uint8_t* sector, std::size_t sectorBytes) {
    ProtectiveMbrInfo info;
    if (sector == nullptr || sectorBytes < kMbrSectorSize) {
        return info;
    }
    info.signatureOk = (sector[kMbrSignatureOffset] == kMbrSignatureByte0 &&
                        sector[kMbrSignatureOffset + 1U] == kMbrSignatureByte1);
    const uint8_t* entry = sector + kMbrPartitionTableOffset;
    info.bootIndicator = entry[0];
    info.osType = entry[4];
    info.eeStartLba = loadLe32(entry + 8);
    info.eeSizeInLba = loadLe32(entry + 12);
    info.eeEntryPresent = (info.osType == kProtectiveMbrOsType);
    return info;
}

bool gptSignaturePresent(const uint8_t* buffer, std::size_t bufferSize) {
    static const uint8_t kMagic[8] = {0x45U, 0x46U, 0x49U, 0x20U,
                                      0x50U, 0x41U, 0x52U, 0x54U};
    if (buffer == nullptr || bufferSize < 8U) {
        return false;
    }
    return std::memcmp(buffer, kMagic, sizeof(kMagic)) == 0;
}

std::vector<uint8_t> encodeGptHeader(const GptHeaderRaw& header) {
    std::vector<uint8_t> buffer(kGptHeaderSize, 0);
    std::memcpy(buffer.data(), "EFI PART", 8);
    storeLe32(buffer.data() + 8, header.revision);
    storeLe32(buffer.data() + 12, header.headerSize);
    storeLe32(buffer.data() + 16, 0);
    storeLe32(buffer.data() + 20, 0);
    storeLe64(buffer.data() + 24, header.myLba);
    storeLe64(buffer.data() + 32, header.alternateLba);
    storeLe64(buffer.data() + 40, header.firstUsableLba);
    storeLe64(buffer.data() + 48, header.lastUsableLba);
    header.diskGuid.toWire(buffer.data() + 56);
    storeLe64(buffer.data() + 72, header.partitionEntryLba);
    storeLe32(buffer.data() + 80, header.numberOfPartitionEntries);
    storeLe32(buffer.data() + 84, header.sizeOfPartitionEntry);
    storeLe32(buffer.data() + 88, header.partitionEntryArrayCrc32);
    const uint32_t headerCrc = crc32Ieee(buffer.data(), kGptHeaderSize);
    storeLe32(buffer.data() + 16, headerCrc);
    return buffer;
}

bool decodeGptHeader(const uint8_t* buffer, std::size_t bufferSize, GptHeaderRaw& out) {
    if (buffer == nullptr || bufferSize < kGptHeaderSize || !gptSignaturePresent(buffer, bufferSize)) {
        return false;
    }
    out.revision = loadLe32(buffer + 8);
    out.headerSize = loadLe32(buffer + 12);
    out.headerCrc32 = loadLe32(buffer + 16);
    out.myLba = loadLe64(buffer + 24);
    out.alternateLba = loadLe64(buffer + 32);
    out.firstUsableLba = loadLe64(buffer + 40);
    out.lastUsableLba = loadLe64(buffer + 48);
    out.diskGuid = Guid::fromWire(buffer + 56);
    out.partitionEntryLba = loadLe64(buffer + 72);
    out.numberOfPartitionEntries = loadLe32(buffer + 80);
    out.sizeOfPartitionEntry = loadLe32(buffer + 84);
    out.partitionEntryArrayCrc32 = loadLe32(buffer + 88);
    return true;
}

uint32_t recomputeHeaderCrc(const uint8_t* headerBytes, uint32_t headerSize) {
    if (headerBytes == nullptr || headerSize < kGptHeaderSize) {
        throw GptError("cannot recompute header CRC from a truncated header");
    }
    std::vector<uint8_t> copy(headerBytes, headerBytes + headerSize);
    std::memset(copy.data() + 16, 0, 4);
    return crc32Ieee(copy.data(), copy.size());
}

bool headerCrcMatches(const uint8_t* sector, std::size_t sectorBytes, const GptHeaderRaw& header) {
    if (sector == nullptr || header.headerSize < kGptHeaderSize ||
        uint64_t(header.headerSize) > uint64_t(sectorBytes)) {
        return false;
    }
    std::vector<uint8_t> copy(sector, sector + header.headerSize);
    std::memset(copy.data() + 16, 0, 4);
    const uint32_t computed = crc32Ieee(copy.data(), copy.size());
    return computed == header.headerCrc32;
}

std::vector<uint8_t> encodePartitionEntry(const PartitionEntry& entry, uint32_t entrySize) {
    if (entrySize < kPartitionEntrySize || !isPowerOfTwo(entrySize)) {
        throw GptError("SizeOfPartitionEntry must be >= 128 and a power of two");
    }
    std::vector<uint8_t> record(static_cast<std::size_t>(entrySize), 0);
    entry.typeGuid.toWire(record.data() + 0);
    entry.uniqueGuid.toWire(record.data() + 16);
    storeLe64(record.data() + 32, entry.firstLba);
    storeLe64(record.data() + 40, entry.lastLba);
    storeLe64(record.data() + 48, entry.attributes);
    const std::vector<uint8_t> nameBytes = encodePartitionNameUtf16Le(entry.name);
    std::memcpy(record.data() + 56, nameBytes.data(), 72);
    return record;
}

bool decodePartitionEntry(const uint8_t* bytes, uint32_t entrySize, PartitionEntry& out) {
    if (bytes == nullptr || entrySize < kPartitionEntrySize) {
        return false;
    }
    out = PartitionEntry{};
    out.typeGuid = Guid::fromWire(bytes + 0);
    out.uniqueGuid = Guid::fromWire(bytes + 16);
    out.firstLba = loadLe64(bytes + 32);
    out.lastLba = loadLe64(bytes + 40);
    out.attributes = loadLe64(bytes + 48);
    out.name = utf16LeToUtf8(bytes + 56, 72);
    return true;
}

std::vector<uint8_t> encodeEntryArray(const std::vector<PartitionEntry>& entries,
                                      uint32_t numberOfEntries, uint32_t entrySize) {
    if (entrySize < kPartitionEntrySize || !isPowerOfTwo(entrySize)) {
        throw GptError("SizeOfPartitionEntry must be >= 128 and a power of two");
    }
    if (entries.size() > static_cast<std::size_t>(numberOfEntries)) {
        throw GptError("number of partitions exceeds NumberOfPartitionEntries");
    }
    const uint64_t totalBytes = uint64_t(numberOfEntries) * uint64_t(entrySize);
    std::vector<uint8_t> array(static_cast<std::size_t>(totalBytes), 0);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::vector<uint8_t> record = encodePartitionEntry(entries[i], entrySize);
        std::memcpy(array.data() + i * static_cast<std::size_t>(entrySize),
                    record.data(), record.size());
    }
    return array;
}

bool rangesOverlap(uint64_t firstA, uint64_t lastA, uint64_t firstB, uint64_t lastB) {
    if (firstA > lastA || firstB > lastB) {
        return false;
    }
    return !(lastA < firstB || lastB < firstA);
}

bool validatePartitionRanges(const std::vector<PartitionEntry>& entries,
                             uint64_t firstUsableLba, uint64_t lastUsableLba,
                             std::string* errorMessage) {
    auto fail = [errorMessage](const std::string& message) {
        if (errorMessage != nullptr) {
            *errorMessage = message;
        }
        return false;
    };
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const PartitionEntry& entry = entries[i];
        if (entry.firstLba > entry.lastLba) {
            return fail("partition " + std::to_string(i) + " has an inverted LBA range");
        }
        if (entry.firstLba < firstUsableLba || entry.lastLba > lastUsableLba) {
            return fail("partition '" + entry.name + "' range [" +
                        std::to_string(entry.firstLba) + "," + std::to_string(entry.lastLba) +
                        "] is outside [" + std::to_string(firstUsableLba) + "," +
                        std::to_string(lastUsableLba) + "]");
        }
        for (std::size_t j = i + 1; j < entries.size(); ++j) {
            const PartitionEntry& other = entries[j];
            if (rangesOverlap(entry.firstLba, entry.lastLba, other.firstLba, other.lastLba)) {
                return fail("partitions '" + entry.name + "' and '" + other.name +
                            "' have overlapping LBA ranges");
            }
        }
    }
    return true;
}

MemoryBlockDevice::MemoryBlockDevice(uint64_t byteCount)
    : bytes_(static_cast<std::size_t>(byteCount), 0) {
    if (byteCount > static_cast<uint64_t>(std::numeric_limits<std::size_t>::max())) {
        throw GptError("memory block device size exceeds address space");
    }
}

void MemoryBlockDevice::resize(uint64_t newByteCount) {
    if (newByteCount > static_cast<uint64_t>(std::numeric_limits<std::size_t>::max())) {
        throw GptError("memory block device resize exceeds address space");
    }
    bytes_.resize(static_cast<std::size_t>(newByteCount));
}

uint64_t MemoryBlockDevice::byteSize() const {
    return static_cast<uint64_t>(bytes_.size());
}

void MemoryBlockDevice::readAt(uint64_t offset, void* destination, std::size_t size) {
    if (offset > static_cast<uint64_t>(bytes_.size()) ||
        size > static_cast<std::size_t>(static_cast<uint64_t>(bytes_.size()) - offset)) {
        throw GptError("MemoryBlockDevice read beyond device bounds");
    }
    std::memcpy(destination, bytes_.data() + static_cast<std::size_t>(offset), size);
}

void MemoryBlockDevice::writeAt(uint64_t offset, const void* source, std::size_t size) {
    if (offset > static_cast<uint64_t>(bytes_.size()) ||
        size > static_cast<std::size_t>(static_cast<uint64_t>(bytes_.size()) - offset)) {
        throw GptError("MemoryBlockDevice write beyond device bounds");
    }
    std::memcpy(bytes_.data() + static_cast<std::size_t>(offset), source, size);
}

FileBlockDevice::FileBlockDevice(void* fileHandle, uint64_t byteCount)
    : file_(fileHandle), size_(byteCount) {}

FileBlockDevice::~FileBlockDevice() {
    if (file_ != nullptr) {
        std::fclose(static_cast<FILE*>(file_));
        file_ = nullptr;
    }
}

std::unique_ptr<FileBlockDevice> FileBlockDevice::open(const std::string& path) {
    FILE* handle = std::fopen(path.c_str(), "r+b");
    if (handle == nullptr) {
        throw GptError("cannot open block device image for read/write: " + path);
    }
    if (std::fseek(handle, 0, SEEK_END) != 0) {
        std::fclose(handle);
        throw GptError("cannot seek to end of image: " + path);
    }
    const long endOffset = std::ftell(handle);
    if (endOffset < 0) {
        std::fclose(handle);
        throw GptError("cannot determine image size: " + path);
    }
    if (std::fseek(handle, 0, SEEK_SET) != 0) {
        std::fclose(handle);
        throw GptError("cannot rewind image: " + path);
    }
    return std::unique_ptr<FileBlockDevice>(
        new FileBlockDevice(static_cast<void*>(handle), static_cast<uint64_t>(endOffset)));
}

std::unique_ptr<FileBlockDevice> FileBlockDevice::create(const std::string& path,
                                                         uint64_t byteCount) {
    FILE* handle = std::fopen(path.c_str(), "w+b");
    if (handle == nullptr) {
        throw GptError("cannot create block device image: " + path);
    }
    if (byteCount > 0U) {
        if (byteCount > static_cast<uint64_t>(std::numeric_limits<long>::max())) {
            std::fclose(handle);
            throw GptError("requested image size is too large");
        }
        if (std::fseek(handle, static_cast<long>(byteCount - 1U), SEEK_SET) != 0) {
            std::fclose(handle);
            throw GptError("cannot size image: " + path);
        }
        if (std::fputc(0, handle) == EOF) {
            std::fclose(handle);
            throw GptError("cannot allocate image bytes: " + path);
        }
        if (std::fseek(handle, 0, SEEK_SET) != 0) {
            std::fclose(handle);
            throw GptError("cannot rewind image: " + path);
        }
    }
    return std::unique_ptr<FileBlockDevice>(
        new FileBlockDevice(static_cast<void*>(handle), byteCount));
}

uint64_t FileBlockDevice::byteSize() const {
    return size_;
}

void FileBlockDevice::readAt(uint64_t offset, void* destination, std::size_t size) {
    if (offset > size_ || size > static_cast<std::size_t>(size_ - offset)) {
        throw GptError("FileBlockDevice read beyond image bounds");
    }
    FILE* handle = static_cast<FILE*>(file_);
    if (std::fseek(handle, static_cast<long>(offset), SEEK_SET) != 0) {
        throw GptError("FileBlockDevice seek failed");
    }
    const std::size_t readCount = std::fread(destination, 1, size, handle);
    if (readCount != size) {
        throw GptError("FileBlockDevice short read");
    }
}

void FileBlockDevice::writeAt(uint64_t offset, const void* source, std::size_t size) {
    if (offset > size_ || size > static_cast<std::size_t>(size_ - offset)) {
        throw GptError("FileBlockDevice write beyond image bounds");
    }
    FILE* handle = static_cast<FILE*>(file_);
    if (std::fseek(handle, static_cast<long>(offset), SEEK_SET) != 0) {
        throw GptError("FileBlockDevice seek failed");
    }
    const std::size_t writtenCount = std::fwrite(source, 1, size, handle);
    if (writtenCount != size) {
        throw GptError("FileBlockDevice short write");
    }
}

void FileBlockDevice::flush() {
    if (file_ != nullptr) {
        std::fflush(static_cast<FILE*>(file_));
    }
}

GptDisk::GptDisk(BlockDevice& device, uint32_t sectorSize)
    : device_(device), sectorSize_(sectorSize) {}

std::unique_ptr<GptDisk> GptDisk::create(BlockDevice& device, uint32_t sectorSize,
                                         const CreateOptions& options) {
    if (!sectorSizeSupported(sectorSize)) {
        throw GptError("unsupported sector size: must be a power of two and at least 512");
    }
    if (options.entrySize < kPartitionEntrySize || !isPowerOfTwo(options.entrySize)) {
        throw GptError("CreateOptions.entrySize must be >= 128 and a power of two");
    }
    if (options.numberOfEntries < kDefaultNumberOfEntries) {
        throw GptError("CreateOptions.numberOfEntries must be at least 128");
    }
    const uint64_t arrayBytes =
        uint64_t(options.numberOfEntries) * uint64_t(options.entrySize);
    if (arrayBytes > kMaxEntryArrayBytes) {
        throw GptError("partition entry array exceeds the supported maximum");
    }
    const uint64_t deviceBytes = device.byteSize();
    if (deviceBytes == 0 || deviceBytes % uint64_t(sectorSize) != 0) {
        throw GptError("block device size must be a positive multiple of the sector size");
    }
    const uint64_t totalSectors = deviceBytes / uint64_t(sectorSize);
    const uint64_t arraySectors = ceilDiv(arrayBytes, uint64_t(sectorSize));
    const uint64_t firstUsable = 2U + arraySectors;
    const uint64_t lastUsable = totalSectors - arraySectors - 2U;
    if (lastUsable < firstUsable) {
        throw GptError("block device is too small to hold mirrored GPT tables");
    }

    auto disk = std::unique_ptr<GptDisk>(new GptDisk(device, sectorSize));
    disk->totalSectors_ = totalSectors;
    disk->lastLba_ = totalSectors - 1U;
    disk->numberOfEntries_ = options.numberOfEntries;
    disk->entrySize_ = options.entrySize;
    disk->entryArrayBytes_ = arrayBytes;
    disk->entryArraySectors_ = arraySectors;
    disk->firstUsableLba_ = firstUsable;
    disk->lastUsableLba_ = lastUsable;
    disk->diskGuid_ = options.diskGuid.isZero() ? Guid::random() : options.diskGuid;

    const std::array<uint8_t, kMbrSectorSize> mbr = encodeProtectiveMbr(totalSectors);
    device.writeAt(0, mbr.data(), mbr.size());
    disk->commit();
    return disk;
}

std::unique_ptr<GptDisk> GptDisk::load(BlockDevice& device, uint32_t sectorSize,
                                       LoadReport* reportPointer) {
    if (!sectorSizeSupported(sectorSize)) {
        throw GptError("unsupported sector size: must be a power of two and at least 512");
    }
    const uint64_t deviceBytes = device.byteSize();
    if (deviceBytes == 0 || deviceBytes % uint64_t(sectorSize) != 0) {
        throw GptError("block device size must be a positive multiple of the sector size");
    }
    const uint64_t totalSectors = deviceBytes / uint64_t(sectorSize);

    LoadReport embeddedReport;
    LoadReport& report = (reportPointer != nullptr) ? *reportPointer : embeddedReport;
    report = LoadReport{};

    std::vector<uint8_t> mbrSector(static_cast<std::size_t>(sectorSize), 0);
    bool mbrReadable = true;
    try {
        device.readAt(0, mbrSector.data(), mbrSector.size());
    } catch (const std::exception&) {
        mbrReadable = false;
    }
    const ProtectiveMbrInfo mbr = decodeProtectiveMbr(mbrSector.data(), mbrSector.size());
    report.mbrValidBefore = mbrReadable && mbr.validFor(totalSectors);
    if (!report.mbrValidBefore) {
        report.issues.push_back("protective MBR is missing, malformed, or does not cover the disk");
    }

    ProbedSide primary = probeSide(device, sectorSize, 1, totalSectors);
    ProbedSide backupEnd = probeSide(device, sectorSize, totalSectors - 1U, totalSectors);
    ProbedSide backupStale;
    bool hasStaleBackup = false;
    if (primary.headerDecoded && primary.header.alternateLba != totalSectors - 1U &&
        primary.header.alternateLba < totalSectors) {
        backupStale = probeSide(device, sectorSize, primary.header.alternateLba, totalSectors);
        hasStaleBackup = true;
    }

    report.primaryHeaderCrcOk = primary.headerCrcOk;
    report.primaryEntryCrcOk = primary.entryCrcOk;
    report.primarySelfLbaOk = primary.selfLbaOk;
    report.primaryTableValid = primary.fullyValid();
    report.backupHeaderCrcOk = backupEnd.headerCrcOk;
    report.backupEntryCrcOk = backupEnd.entryCrcOk;
    report.backupSelfLbaOk = backupEnd.selfLbaOk;
    report.backupTableValid = backupEnd.fullyValid();

    if (!primary.signatureOk) {
        report.issues.push_back("primary GPT header signature 'EFI PART' missing at LBA 1");
    } else {
        if (!primary.headerCrcOk) report.issues.push_back("primary GPT header CRC32 mismatch");
        if (!primary.selfLbaOk) report.issues.push_back("primary GPT header MyLBA is not LBA 1");
        if (!primary.paramsOk) report.issues.push_back("primary GPT header parameters failed validation");
        if (primary.headerCrcOk && primary.paramsOk && !primary.entryCrcOk) {
            report.issues.push_back("primary partition entry array CRC32 mismatch");
        }
        if (primary.entryCrcOk && !primary.semanticOk) {
            report.issues.push_back("primary partition ranges invalid: " + primary.semanticError);
        }
    }
    if (!backupEnd.signatureOk) {
        report.issues.push_back("backup GPT header signature missing at the last LBA");
    } else {
        if (!backupEnd.headerCrcOk) report.issues.push_back("backup GPT header CRC32 mismatch");
        if (!backupEnd.selfLbaOk) report.issues.push_back("backup GPT header MyLBA is not the last LBA");
        if (!backupEnd.paramsOk) report.issues.push_back("backup GPT header parameters failed validation");
        if (backupEnd.headerCrcOk && backupEnd.paramsOk && !backupEnd.entryCrcOk) {
            report.issues.push_back("backup partition entry array CRC32 mismatch");
        }
        if (backupEnd.entryCrcOk && !backupEnd.semanticOk) {
            report.issues.push_back("backup partition ranges invalid: " + backupEnd.semanticError);
        }
    }

    const bool primaryGood = primary.fullyValid();
    const bool endGood = backupEnd.fullyValid();
    const bool staleGood = hasStaleBackup && backupStale.fullyValid();

    const bool tablesIdentical =
        primaryGood && endGood && primary.entryArray == backupEnd.entryArray &&
        primary.header.diskGuid == backupEnd.header.diskGuid &&
        primary.header.firstUsableLba == backupEnd.header.firstUsableLba &&
        primary.header.lastUsableLba == backupEnd.header.lastUsableLba;
    const bool canonicalPointers =
        primaryGood && endGood && primary.header.myLba == 1U &&
        backupEnd.header.myLba == totalSectors - 1U &&
        primary.header.alternateLba == totalSectors - 1U &&
        backupEnd.header.alternateLba == 1U;

    if (primaryGood && endGood && tablesIdentical && canonicalPointers) {
        auto disk = std::unique_ptr<GptDisk>(new GptDisk(device, sectorSize));
        disk->adoptDecodedState(primary.header, primary.entries);
        if (!report.mbrValidBefore) {
            writeProtectiveMbr(device, totalSectors);
            report.repairs.push_back(
                RepairAction{RepairKind::ProtectiveMbrRewritten,
                              "protective MBR rewritten at LBA 0"});
            report.healed = true;
        }
        return disk;
    }

    const ProbedSide* source = nullptr;
    enum class SourceKind { Primary, EndBackup, StaleBackup };
    SourceKind sourceKind = SourceKind::Primary;
    if (endGood) {
        source = &backupEnd;
        sourceKind = SourceKind::EndBackup;
    } else if (primaryGood) {
        source = &primary;
        sourceKind = SourceKind::Primary;
    } else if (staleGood) {
        source = &backupStale;
        sourceKind = SourceKind::StaleBackup;
    } else {
        throw GptError("GPT load failed: no valid primary or backup table could be recovered");
    }

    bool resizeDetected = false;
    if (sourceKind == SourceKind::Primary) {
        resizeDetected = (primary.header.alternateLba != totalSectors - 1U);
    } else if (sourceKind == SourceKind::StaleBackup) {
        resizeDetected = (backupStale.locatedLba != totalSectors - 1U);
    } else {
        const uint64_t sourceArraySectors = ceilDiv(
            uint64_t(source->header.numberOfPartitionEntries) *
                uint64_t(source->header.sizeOfPartitionEntry),
            uint64_t(sectorSize));
        const uint64_t canonicalLastUsable = totalSectors - sourceArraySectors - 2U;
        resizeDetected = (source->header.lastUsableLba != canonicalLastUsable) ||
                         (primaryGood && primary.header.alternateLba != totalSectors - 1U);
    }
    report.resizeDetected = resizeDetected;

    auto disk = std::unique_ptr<GptDisk>(new GptDisk(device, sectorSize));
    disk->configureCanonicalGeometry(source->header.numberOfPartitionEntries,
                                    source->header.sizeOfPartitionEntry,
                                    source->header.firstUsableLba,
                                    source->header.lastUsableLba);
    disk->diskGuid_ = source->header.diskGuid;
    disk->partitions_ = source->entries;

    if (!report.mbrValidBefore) {
        writeProtectiveMbr(device, totalSectors);
        report.repairs.push_back(
            RepairAction{RepairKind::ProtectiveMbrRewritten,
                          "protective MBR rewritten at LBA 0"});
    }

    disk->writeTablesBackupFirst(source->entryArray);
    report.healed = true;

    RepairKind actionKind = RepairKind::None;
    std::string actionDetail;
    if (sourceKind == SourceKind::Primary) {
        if (resizeDetected) {
            actionKind = RepairKind::BackupMigratedResize;
            actionDetail = "backup table migrated from old AlternateLBA " +
                           std::to_string(primary.header.alternateLba) + " to new last LBA " +
                           std::to_string(totalSectors - 1U) +
                           "; LastUsableLBA extended to " +
                           std::to_string(disk->lastUsableLba_);
        } else {
            actionKind = RepairKind::BackupRebuiltFromPrimary;
            actionDetail = "backup header and entry array rebuilt at LBA " +
                           std::to_string(totalSectors - 1U) + " from intact primary table";
        }
    } else if (sourceKind == SourceKind::StaleBackup) {
        actionKind = RepairKind::BackupMigratedResize;
        actionDetail = "stale backup at LBA " + std::to_string(backupStale.locatedLba) +
                       " migrated to new last LBA " + std::to_string(totalSectors - 1U) +
                       " and primary table restored at LBA 1";
    } else if (primaryGood) {
        actionKind = RepairKind::TablesReconciledFromBackup;
        actionDetail = "both tables were structurally valid but divergent; canonical primary "
                       "rebuilt from the backup (backup-first commit generation)";
    } else {
        actionKind = RepairKind::PrimaryRebuiltFromBackup;
        actionDetail = "primary header and entry array rebuilt at LBA 1 from intact backup at LBA " +
                       std::to_string(totalSectors - 1U);
    }
    report.repairs.push_back(RepairAction{actionKind, actionDetail});

    const ProbedSide verifyPrimary = probeSide(device, sectorSize, 1, totalSectors);
    const ProbedSide verifyBackup = probeSide(device, sectorSize, totalSectors - 1U, totalSectors);
    if (!verifyPrimary.fullyValid() || !verifyBackup.fullyValid()) {
        throw GptError("GPT self-heal verification failed: repaired tables still fail validation");
    }

    return disk;
}

uint64_t GptDisk::alignmentSectors(uint64_t alignmentBytes) const {
    if (alignmentBytes == 0) {
        return 1;
    }
    if (alignmentBytes % uint64_t(sectorSize_) != 0) {
        throw GptError("alignment granularity must be a multiple of the sector size");
    }
    return alignmentBytes / uint64_t(sectorSize_);
}

void GptDisk::checkRangeAcceptable(uint64_t firstLba, uint64_t lastLba,
                                   std::size_t excludeIndex) const {
    if (firstLba > lastLba) {
        throw GptError("partition end LBA precedes start LBA");
    }
    if (firstLba < firstUsableLba_ || lastLba > lastUsableLba_) {
        throw GptError("partition range [" + std::to_string(firstLba) + "," +
                       std::to_string(lastLba) + "] is outside usable LBA range [" +
                       std::to_string(firstUsableLba_) + "," + std::to_string(lastUsableLba_) + "]");
    }
    for (std::size_t i = 0; i < partitions_.size(); ++i) {
        if (i == excludeIndex) {
            continue;
        }
        const PartitionEntry& existing = partitions_[i];
        if (rangesOverlap(firstLba, lastLba, existing.firstLba, existing.lastLba)) {
            throw GptError("partition range overlaps existing partition '" + existing.name +
                           "' [" + std::to_string(existing.firstLba) + "," +
                           std::to_string(existing.lastLba) + "]");
        }
    }
}

uint64_t GptDisk::allocateAligned(uint64_t neededSectors, uint64_t alignmentSectorsValue,
                                  std::size_t excludeIndex) const {
    if (neededSectors == 0) {
        throw GptError("partition size must be non-zero");
    }
    struct Interval {
        uint64_t first;
        uint64_t last;
    };
    std::vector<Interval> occupied;
    occupied.reserve(partitions_.size());
    for (std::size_t i = 0; i < partitions_.size(); ++i) {
        if (i == excludeIndex) {
            continue;
        }
        occupied.push_back({partitions_[i].firstLba, partitions_[i].lastLba});
    }
    std::sort(occupied.begin(), occupied.end(),
              [](const Interval& a, const Interval& b) { return a.first < b.first; });

    auto tryGap = [&](uint64_t gapFirst, uint64_t gapLast) -> uint64_t {
        if (gapFirst > gapLast) {
            return kNoLba;
        }
        const uint64_t start = alignUpLba(gapFirst, alignmentSectorsValue);
        if (start > gapLast || neededSectors > gapLast - start + 1U) {
            return kNoLba;
        }
        const uint64_t end = start + neededSectors - 1U;
        if (end > gapLast) {
            return kNoLba;
        }
        return start;
    };

    if (occupied.empty()) {
        const uint64_t start = tryGap(firstUsableLba_, lastUsableLba_);
        if (start != kNoLba) {
            return start;
        }
    } else {
        uint64_t start = tryGap(firstUsableLba_, occupied.front().first - 1U);
        if (start != kNoLba) {
            return start;
        }
        for (std::size_t i = 0; i + 1U < occupied.size(); ++i) {
            const uint64_t gapFirst = occupied[i].last + 1U;
            const uint64_t gapLast = occupied[i + 1].first - 1U;
            start = tryGap(gapFirst, gapLast);
            if (start != kNoLba) {
                return start;
            }
        }
        start = tryGap(occupied.back().last + 1U, lastUsableLba_);
        if (start != kNoLba) {
            return start;
        }
    }
    throw GptError("no free LBA gap satisfies the requested size and alignment");
}

void GptDisk::validateRequestGeometry(const PartitionRequest& request, uint64_t& firstLba,
                                      uint64_t& lastLba, std::size_t excludeIndex) const {
    if (request.typeGuid.isZero()) {
        throw GptError("partition type GUID must not be the all-zero GUID");
    }
    const uint64_t alignmentSectorsValue = alignmentSectors(request.alignmentBytes);
    if (request.startLba != 0 || request.endLba != 0) {
        if (request.startLba == 0 || request.endLba == 0) {
            throw GptError("an explicit LBA range requires both startLba and endLba");
        }
        firstLba = request.startLba;
        lastLba = request.endLba;
        checkRangeAcceptable(firstLba, lastLba, excludeIndex);
        return;
    }
    if (request.sizeBytes == 0) {
        throw GptError("partition request must provide sizeBytes or an explicit LBA range");
    }
    const uint64_t neededSectors = ceilDiv(request.sizeBytes, uint64_t(sectorSize_));
    firstLba = allocateAligned(neededSectors, alignmentSectorsValue, excludeIndex);
    lastLba = firstLba + neededSectors - 1U;
    checkRangeAcceptable(firstLba, lastLba, excludeIndex);
}

std::vector<uint8_t> GptDisk::buildEntryArray() const {
    if (partitions_.size() > static_cast<std::size_t>(numberOfEntries_)) {
        throw GptError("partition entry table is full");
    }
    return encodeEntryArray(partitions_, numberOfEntries_, entrySize_);
}

GptHeaderRaw GptDisk::makeHeader(bool primary, uint32_t entriesCrc) const {
    GptHeaderRaw header;
    header.revision = kGptRevision1_0;
    header.headerSize = kGptHeaderSize;
    header.myLba = primary ? primaryHeaderLba() : backupHeaderLba();
    header.alternateLba = primary ? backupHeaderLba() : primaryHeaderLba();
    header.firstUsableLba = firstUsableLba_;
    header.lastUsableLba = lastUsableLba_;
    header.diskGuid = diskGuid_;
    header.partitionEntryLba = primary ? primaryEntryLba() : backupEntryLba();
    header.numberOfPartitionEntries = numberOfEntries_;
    header.sizeOfPartitionEntry = entrySize_;
    header.partitionEntryArrayCrc32 = entriesCrc;
    return header;
}

void GptDisk::writeTablesBackupFirst(const std::vector<uint8_t>& entryArray) {
    if (entryArray.size() != static_cast<std::size_t>(entryArrayBytes_)) {
        throw GptError("internal error: entry array size does not match header parameters");
    }
    const uint32_t entriesCrc = crc32Ieee(entryArray.data(), entryArray.size());
    const std::vector<uint8_t> primaryHeader = encodeGptHeader(makeHeader(true, entriesCrc));
    const std::vector<uint8_t> backupHeader = encodeGptHeader(makeHeader(false, entriesCrc));

    device_.writeAt(backupEntryLba() * uint64_t(sectorSize_), entryArray.data(), entryArray.size());
    device_.writeAt(backupHeaderLba() * uint64_t(sectorSize_), backupHeader.data(),
                    backupHeader.size());
    device_.writeAt(primaryEntryLba() * uint64_t(sectorSize_), entryArray.data(), entryArray.size());
    device_.writeAt(primaryHeaderLba() * uint64_t(sectorSize_), primaryHeader.data(),
                    primaryHeader.size());
    device_.flush();
}

void GptDisk::configureCanonicalGeometry(uint32_t numberOfEntries, uint32_t entrySize,
                                        uint64_t sourceFirstUsable,
                                        uint64_t sourceLastUsable) {
    totalSectors_ = device_.byteSize() / uint64_t(sectorSize_);
    lastLba_ = totalSectors_ - 1U;
    numberOfEntries_ = numberOfEntries;
    entrySize_ = entrySize;
    entryArrayBytes_ = uint64_t(numberOfEntries) * uint64_t(entrySize);
    entryArraySectors_ = ceilDiv(entryArrayBytes_, uint64_t(sectorSize_));
    const uint64_t canonicalFirst = 2U + entryArraySectors_;
    const uint64_t canonicalLast = lastLba_ - entryArraySectors_ - 1U;
    if (canonicalLast < canonicalFirst) {
        throw GptError("block device is too small to hold mirrored GPT tables");
    }
    firstUsableLba_ = (sourceFirstUsable >= canonicalFirst && sourceFirstUsable <= canonicalLast)
                          ? sourceFirstUsable
                          : canonicalFirst;
    lastUsableLba_ = canonicalLast;
    (void)sourceLastUsable;
}

void GptDisk::adoptDecodedState(const GptHeaderRaw& header,
                                std::vector<PartitionEntry> entries) {
    totalSectors_ = device_.byteSize() / uint64_t(sectorSize_);
    lastLba_ = totalSectors_ - 1U;
    numberOfEntries_ = header.numberOfPartitionEntries;
    entrySize_ = header.sizeOfPartitionEntry;
    entryArrayBytes_ =
        uint64_t(header.numberOfPartitionEntries) * uint64_t(header.sizeOfPartitionEntry);
    entryArraySectors_ = ceilDiv(entryArrayBytes_, uint64_t(sectorSize_));
    firstUsableLba_ = header.firstUsableLba;
    lastUsableLba_ = header.lastUsableLba;
    diskGuid_ = header.diskGuid;
    partitions_ = std::move(entries);
}

PartitionInfo GptDisk::makeInfo(std::size_t index) const {
    const PartitionEntry& entry = partitions_.at(index);
    PartitionInfo info;
    info.index = index;
    info.name = entry.name;
    info.typeGuid = entry.typeGuid;
    info.uniqueGuid = entry.uniqueGuid;
    info.firstLba = entry.firstLba;
    info.lastLba = entry.lastLba;
    info.attributes = entry.attributes;
    return info;
}

PartitionInfo GptDisk::partitionInfo(std::size_t index) const {
    return makeInfo(index);
}

PartitionInfo GptDisk::addPartition(const PartitionRequest& request) {
    if (partitions_.size() >= static_cast<std::size_t>(numberOfEntries_)) {
        throw GptError("GPT partition entry array is full (128 slots)");
    }
    uint64_t firstLba = 0;
    uint64_t lastLba = 0;
    validateRequestGeometry(request, firstLba, lastLba, partitions_.size());

    PartitionEntry entry;
    entry.typeGuid = request.typeGuid;
    entry.uniqueGuid = request.uniqueGuid.isZero() ? Guid::random() : request.uniqueGuid;
    entry.firstLba = firstLba;
    entry.lastLba = lastLba;
    entry.attributes = request.attributes;
    entry.name = request.name;
    (void)encodePartitionNameUtf16Le(entry.name);

    partitions_.push_back(std::move(entry));
    commit();
    return makeInfo(partitions_.size() - 1U);
}

void GptDisk::removePartition(std::size_t index) {
    if (index >= partitions_.size()) {
        throw GptError("partition index out of range");
    }
    partitions_.erase(partitions_.begin() + static_cast<std::ptrdiff_t>(index));
    commit();
}

void GptDisk::updatePartition(std::size_t index, const PartitionRequest& request) {
    if (index >= partitions_.size()) {
        throw GptError("partition index out of range");
    }
    uint64_t firstLba = 0;
    uint64_t lastLba = 0;
    validateRequestGeometry(request, firstLba, lastLba, index);

    PartitionEntry& entry = partitions_[index];
    entry.typeGuid = request.typeGuid;
    entry.uniqueGuid = request.uniqueGuid.isZero() ? entry.uniqueGuid : request.uniqueGuid;
    entry.firstLba = firstLba;
    entry.lastLba = lastLba;
    entry.attributes = request.attributes;
    entry.name = request.name;
    (void)encodePartitionNameUtf16Le(entry.name);
    commit();
}

void GptDisk::renamePartition(std::size_t index, const std::string& nameUtf8) {
    if (index >= partitions_.size()) {
        throw GptError("partition index out of range");
    }
    (void)encodePartitionNameUtf16Le(nameUtf8);
    partitions_[index].name = nameUtf8;
    commit();
}

void GptDisk::setPartitionAttributes(std::size_t index, uint64_t attributes) {
    if (index >= partitions_.size()) {
        throw GptError("partition index out of range");
    }
    partitions_[index].attributes = attributes;
    commit();
}

void GptDisk::resizePartition(std::size_t index, uint64_t newSizeBytes) {
    if (index >= partitions_.size()) {
        throw GptError("partition index out of range");
    }
    if (newSizeBytes == 0U) {
        throw GptError("new partition size must be non-zero");
    }
    PartitionEntry& entry = partitions_[index];
    const uint64_t neededSectors = ceilDiv(newSizeBytes, uint64_t(sectorSize_));
    const uint64_t newLastLba = entry.firstLba + neededSectors - 1U;
    checkRangeAcceptable(entry.firstLba, newLastLba, index);
    entry.lastLba = newLastLba;
    commit();
}

void GptDisk::commit() {
    std::string errorMessage;
    if (!validatePartitionRanges(partitions_, firstUsableLba_, lastUsableLba_, &errorMessage)) {
        throw GptError("refusing to commit invalid partition table: " + errorMessage);
    }
    if (partitions_.size() > static_cast<std::size_t>(numberOfEntries_)) {
        throw GptError("partition entry array is full");
    }
    const std::vector<uint8_t> entryArray = buildEntryArray();
    writeTablesBackupFirst(entryArray);
}

} // namespace gpt
