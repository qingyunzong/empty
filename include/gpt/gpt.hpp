#ifndef GPT_CORE_GPT_HPP
#define GPT_CORE_GPT_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace gpt {

constexpr uint32_t kSectorSize512 = 512U;
constexpr uint32_t kSectorSize4096 = 4096U;
constexpr uint32_t kDefaultNumberOfEntries = 128U;
constexpr uint32_t kPartitionEntrySize = 128U;
constexpr uint32_t kGptHeaderSize = 92U;
constexpr uint32_t kMbrSectorSize = 512U;
constexpr uint32_t kMbrPartitionTableOffset = 446U;
constexpr uint32_t kMbrSignatureOffset = 510U;
constexpr uint8_t kMbrSignatureByte0 = 0x55U;
constexpr uint8_t kMbrSignatureByte1 = 0xAAU;
constexpr uint8_t kProtectiveMbrOsType = 0xEEU;
constexpr uint32_t kU32Cap = 0xFFFFFFFFU;
constexpr uint32_t kGptRevision1_0 = 0x00010000U;
constexpr uint64_t kDefaultAlignmentBytes = 1024ULL * 1024ULL;
constexpr std::size_t kMaxEntryArrayBytes = 64U * 1024U * 1024U;

constexpr uint64_t kAttributeRequiredPartition = 1ULL << 0;
constexpr uint64_t kAttributeNoBlockIoProtocol = 1ULL << 1;
constexpr uint64_t kAttributeLegacyBiosBootable = 1ULL << 2;
constexpr uint64_t kMicrosoftAttributeReadOnly = 1ULL << 60;
constexpr uint64_t kMicrosoftAttributeShadowCopy = 1ULL << 62;
constexpr uint64_t kMicrosoftAttributeNoDriveLetter = 1ULL << 63;

class GptError : public std::runtime_error {
public:
    explicit GptError(const std::string& message) : std::runtime_error(message) {}
};

uint32_t crc32Ieee(const void* data, std::size_t size);

bool isPowerOfTwo(uint32_t value);
uint64_t alignUpLba(uint64_t lba, uint64_t alignmentSectors);
uint64_t ceilDiv(uint64_t numerator, uint64_t denominator);

struct Guid {
    std::array<uint8_t, 16> wire{};

    Guid() = default;
    explicit Guid(const std::array<uint8_t, 16>& wireBytes) : wire(wireBytes) {}

    bool isZero() const noexcept;
    bool operator==(const Guid& other) const noexcept { return wire == other.wire; }
    bool operator!=(const Guid& other) const noexcept { return !(wire == other.wire); }

    std::string toString() const;
    static Guid parse(const std::string& text);
    static Guid random();
    static Guid fromWire(const uint8_t* bytes);
    void toWire(uint8_t* bytes) const;

    static Guid efiSystemPartition();
    static Guid microsoftReservedPartition();
    static Guid microsoftBasicData();
    static Guid windowsRecoveryEnvironment();
    static Guid linuxFilesystem();
    static Guid linuxSwap();
    static Guid linuxLvm();
    static Guid linuxRaid();
};

std::string knownGuidName(const Guid& guid);

std::string utf16LeToUtf8(const uint8_t* data, std::size_t byteCount);
std::vector<uint8_t> encodePartitionNameUtf16Le(const std::string& utf8Name);

struct PartitionEntry {
    Guid typeGuid;
    Guid uniqueGuid;
    uint64_t firstLba = 0;
    uint64_t lastLba = 0;
    uint64_t attributes = 0;
    std::string name;

    bool isUsed() const noexcept { return !typeGuid.isZero(); }
};

struct ProtectiveMbrInfo {
    bool signatureOk = false;
    bool eeEntryPresent = false;
    uint8_t bootIndicator = 0;
    uint8_t osType = 0;
    uint32_t eeStartLba = 0;
    uint32_t eeSizeInLba = 0;

    bool validFor(uint64_t totalSectors) const;
};

std::array<uint8_t, kMbrSectorSize> encodeProtectiveMbr(uint64_t totalSectors);
ProtectiveMbrInfo decodeProtectiveMbr(const uint8_t* sector, std::size_t sectorBytes);

struct GptHeaderRaw {
    uint32_t revision = kGptRevision1_0;
    uint32_t headerSize = kGptHeaderSize;
    uint32_t headerCrc32 = 0;
    uint64_t myLba = 0;
    uint64_t alternateLba = 0;
    uint64_t firstUsableLba = 0;
    uint64_t lastUsableLba = 0;
    Guid diskGuid;
    uint64_t partitionEntryLba = 0;
    uint32_t numberOfPartitionEntries = kDefaultNumberOfEntries;
    uint32_t sizeOfPartitionEntry = kPartitionEntrySize;
    uint32_t partitionEntryArrayCrc32 = 0;
};

bool gptSignaturePresent(const uint8_t* buffer, std::size_t bufferSize);
std::vector<uint8_t> encodeGptHeader(const GptHeaderRaw& header);
bool decodeGptHeader(const uint8_t* buffer, std::size_t bufferSize, GptHeaderRaw& out);
uint32_t recomputeHeaderCrc(const uint8_t* headerBytes, uint32_t headerSize);
bool headerCrcMatches(const uint8_t* sector, std::size_t sectorBytes, const GptHeaderRaw& header);

std::vector<uint8_t> encodePartitionEntry(const PartitionEntry& entry, uint32_t entrySize);
bool decodePartitionEntry(const uint8_t* bytes, uint32_t entrySize, PartitionEntry& out);
std::vector<uint8_t> encodeEntryArray(const std::vector<PartitionEntry>& entries,
                                      uint32_t numberOfEntries, uint32_t entrySize);

bool rangesOverlap(uint64_t firstA, uint64_t lastA, uint64_t firstB, uint64_t lastB);
bool validatePartitionRanges(const std::vector<PartitionEntry>& entries,
                             uint64_t firstUsableLba, uint64_t lastUsableLba,
                             std::string* errorMessage = nullptr);

class BlockDevice {
public:
    virtual ~BlockDevice() = default;

    virtual uint64_t byteSize() const = 0;
    virtual void readAt(uint64_t offset, void* destination, std::size_t size) = 0;
    virtual void writeAt(uint64_t offset, const void* source, std::size_t size) = 0;
    virtual void flush() {}
};

class MemoryBlockDevice final : public BlockDevice {
public:
    explicit MemoryBlockDevice(uint64_t byteCount);

    void resize(uint64_t newByteCount);
    uint64_t byteSize() const override;
    void readAt(uint64_t offset, void* destination, std::size_t size) override;
    void writeAt(uint64_t offset, const void* source, std::size_t size) override;

    std::vector<uint8_t>& buffer() noexcept { return bytes_; }
    const std::vector<uint8_t>& buffer() const noexcept { return bytes_; }

private:
    std::vector<uint8_t> bytes_;
};

class FileBlockDevice final : public BlockDevice {
public:
    static std::unique_ptr<FileBlockDevice> open(const std::string& path);
    static std::unique_ptr<FileBlockDevice> create(const std::string& path, uint64_t byteCount);

    ~FileBlockDevice() override;
    FileBlockDevice(const FileBlockDevice&) = delete;
    FileBlockDevice& operator=(const FileBlockDevice&) = delete;

    uint64_t byteSize() const override;
    void readAt(uint64_t offset, void* destination, std::size_t size) override;
    void writeAt(uint64_t offset, const void* source, std::size_t size) override;
    void flush() override;

private:
    explicit FileBlockDevice(void* fileHandle, uint64_t byteCount);
    void* file_;
    uint64_t size_;
};

struct CreateOptions {
    Guid diskGuid;
    uint32_t numberOfEntries = kDefaultNumberOfEntries;
    uint32_t entrySize = kPartitionEntrySize;
};

struct PartitionRequest {
    std::string name;
    Guid typeGuid = Guid::linuxFilesystem();
    Guid uniqueGuid;
    uint64_t startLba = 0;
    uint64_t endLba = 0;
    uint64_t sizeBytes = 0;
    uint64_t alignmentBytes = kDefaultAlignmentBytes;
    uint64_t attributes = 0;
};

struct PartitionInfo {
    std::size_t index = 0;
    std::string name;
    Guid typeGuid;
    Guid uniqueGuid;
    uint64_t firstLba = 0;
    uint64_t lastLba = 0;
    uint64_t attributes = 0;

    uint64_t sectorCount() const noexcept { return lastLba - firstLba + 1; }
    uint64_t byteCount(uint32_t sectorSize) const noexcept { return sectorCount() * uint64_t(sectorSize); }
};

enum class RepairKind {
    None,
    ProtectiveMbrRewritten,
    BackupRebuiltFromPrimary,
    PrimaryRebuiltFromBackup,
    BackupMigratedResize,
    TablesReconciledFromBackup
};

struct RepairAction {
    RepairKind kind = RepairKind::None;
    std::string detail;
};

struct LoadReport {
    bool mbrValidBefore = false;
    bool primaryHeaderCrcOk = false;
    bool primaryEntryCrcOk = false;
    bool primarySelfLbaOk = false;
    bool primaryTableValid = false;
    bool backupHeaderCrcOk = false;
    bool backupEntryCrcOk = false;
    bool backupSelfLbaOk = false;
    bool backupTableValid = false;
    bool resizeDetected = false;
    bool healed = false;
    std::vector<std::string> issues;
    std::vector<RepairAction> repairs;
};

class GptDisk {
public:
    static std::unique_ptr<GptDisk> create(BlockDevice& device, uint32_t sectorSize,
                                           const CreateOptions& options = CreateOptions{});
    static std::unique_ptr<GptDisk> load(BlockDevice& device, uint32_t sectorSize,
                                        LoadReport* report = nullptr);

    uint32_t sectorSize() const noexcept { return sectorSize_; }
    uint64_t totalSectors() const noexcept { return totalSectors_; }
    uint64_t lastLba() const noexcept { return lastLba_; }
    uint64_t firstUsableLba() const noexcept { return firstUsableLba_; }
    uint64_t lastUsableLba() const noexcept { return lastUsableLba_; }
    uint64_t primaryHeaderLba() const noexcept { return 1; }
    uint64_t primaryEntryLba() const noexcept { return 2; }
    uint64_t backupHeaderLba() const noexcept { return lastLba_; }
    uint64_t backupEntryLba() const noexcept { return lastLba_ - entryArraySectors_; }
    uint32_t numberOfEntries() const noexcept { return numberOfEntries_; }
    uint32_t entrySize() const noexcept { return entrySize_; }
    uint64_t entryArrayBytes() const noexcept { return entryArrayBytes_; }
    uint64_t entryArraySectors() const noexcept { return entryArraySectors_; }
    const Guid& diskGuid() const noexcept { return diskGuid_; }
    const std::vector<PartitionEntry>& partitions() const noexcept { return partitions_; }
    std::size_t partitionCount() const noexcept { return partitions_.size(); }
    PartitionInfo partitionInfo(std::size_t index) const;

    PartitionInfo addPartition(const PartitionRequest& request);
    void removePartition(std::size_t index);
    void updatePartition(std::size_t index, const PartitionRequest& request);
    void renamePartition(std::size_t index, const std::string& nameUtf8);
    void setPartitionAttributes(std::size_t index, uint64_t attributes);
    void resizePartition(std::size_t index, uint64_t newSizeBytes);
    void commit();

    uint64_t alignmentSectors(uint64_t alignmentBytes) const;

private:
    GptDisk(BlockDevice& device, uint32_t sectorSize);

    void validateRequestGeometry(const PartitionRequest& request, uint64_t& firstLba,
                                 uint64_t& lastLba, std::size_t excludeIndex) const;
    void checkRangeAcceptable(uint64_t firstLba, uint64_t lastLba, std::size_t excludeIndex) const;
    uint64_t allocateAligned(uint64_t neededSectors, uint64_t alignmentSectorsValue,
                             std::size_t excludeIndex) const;
    std::vector<uint8_t> buildEntryArray() const;
    GptHeaderRaw makeHeader(bool primary, uint32_t entriesCrc) const;
    void writeTablesBackupFirst(const std::vector<uint8_t>& entryArray);
    void configureCanonicalGeometry(uint32_t numberOfEntries, uint32_t entrySize,
                                    uint64_t sourceFirstUsable, uint64_t sourceLastUsable);
    void adoptDecodedState(const GptHeaderRaw& header, std::vector<PartitionEntry> entries);
    PartitionInfo makeInfo(std::size_t index) const;

    BlockDevice& device_;
    uint32_t sectorSize_;
    uint64_t totalSectors_ = 0;
    uint64_t lastLba_ = 0;
    uint64_t firstUsableLba_ = 0;
    uint64_t lastUsableLba_ = 0;
    uint32_t numberOfEntries_ = kDefaultNumberOfEntries;
    uint32_t entrySize_ = kPartitionEntrySize;
    uint64_t entryArrayBytes_ = 0;
    uint64_t entryArraySectors_ = 0;
    Guid diskGuid_;
    std::vector<PartitionEntry> partitions_;
};

} // namespace gpt

#endif
