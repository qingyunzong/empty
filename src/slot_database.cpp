#include "pslot/slot_database.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace pslot {

namespace {

constexpr std::uint32_t kFormatVersion = 1;
constexpr std::size_t kWalHeaderSize = 40;
constexpr std::size_t kWalCrcSize = 4;
constexpr std::uint32_t kWalMagic = 0x314c4157u;
constexpr std::uint32_t kRecordAllocate = 1;
constexpr std::uint32_t kRecordRelease = 2;
constexpr std::size_t kMetaSize = 64;
constexpr std::size_t kCheckpointHeaderSize = 128;
constexpr std::uint32_t kMaxWalRecordSize = 256u * 1024u * 1024u;
constexpr std::uint64_t kMaxSlotCount = 100'000'000ULL;

constexpr char kLockFileName[] = "pslot.lock";
constexpr char kMetaFileName[] = "pslot.meta";
constexpr char kWalFileName[] = "pslot.wal";
constexpr char kCheckpointFileName[] = "pslot.checkpoint";
constexpr char kCheckpointTempFileName[] = "pslot.checkpoint.tmp";
constexpr char kWalCompactTempFileName[] = "pslot.wal.compact.tmp";

constexpr std::array<char, 8> kMetaMagic = {'P', 'S', 'L', 'O', 'T', 'M', 'E', 'T'};
constexpr std::array<char, 8> kCheckpointMagic = {'P', 'S', 'L', 'O', 'T', 'C', 'P', '1'};

void throw_error(SlotErrorCode code, const std::string& message) {
    throw SlotDatabaseError(code, message);
}

SlotDatabaseError io_error(const std::string& operation, int error_number) {
    return SlotDatabaseError(SlotErrorCode::IoError,
                             operation + ": " + std::strerror(error_number));
}

int open_file(const std::filesystem::path& path, int flags, mode_t mode = 0644) {
    const int fd = ::open(path.c_str(), flags, mode);
    if (fd < 0) {
        throw io_error("open " + path.string(), errno);
    }
    return fd;
}

class FileDescriptorGuard {
public:
    explicit FileDescriptorGuard(int fd = -1) noexcept : fd_(fd) {}

    ~FileDescriptorGuard() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    FileDescriptorGuard(const FileDescriptorGuard&) = delete;
    FileDescriptorGuard& operator=(const FileDescriptorGuard&) = delete;

    int get() const noexcept { return fd_; }

    int release() noexcept {
        const int result = fd_;
        fd_ = -1;
        return result;
    }

private:
    int fd_;
};

void write_all(int fd, const void* data, std::size_t size) {
    auto pointer = static_cast<const unsigned char*>(data);
    while (size > 0) {
        const ssize_t written = ::write(fd, pointer, size);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw io_error("write persistent file", errno);
        }
        if (written == 0) {
            throw SlotDatabaseError(SlotErrorCode::IoError, "write persistent file made no progress");
        }
        pointer += static_cast<std::size_t>(written);
        size -= static_cast<std::size_t>(written);
    }
}

void read_all_at(int fd, void* data, std::size_t size, std::uint64_t offset) {
    auto pointer = static_cast<unsigned char*>(data);
    std::size_t done = 0;
    while (done < size) {
        const ssize_t read_count = ::pread(fd, pointer + done, size - done,
                                          static_cast<off_t>(offset + done));
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw io_error("read persistent file", errno);
        }
        if (read_count == 0) {
            throw SlotDatabaseError(SlotErrorCode::CorruptWal, "unexpected end of WAL record");
        }
        done += static_cast<std::size_t>(read_count);
    }
}

std::vector<std::uint8_t> read_whole_file(const std::filesystem::path& path,
                                          std::size_t max_size) {
    FileDescriptorGuard fd(open_file(path, O_RDONLY | O_CLOEXEC));
    struct stat status{};
    if (::fstat(fd.get(), &status) != 0) {
        throw io_error("fstat " + path.string(), errno);
    }
    if (status.st_size < 0 || static_cast<std::uint64_t>(status.st_size) > max_size) {
        throw SlotDatabaseError(SlotErrorCode::CorruptMetadata, "persistent file has invalid size");
    }

    std::vector<std::uint8_t> data(static_cast<std::size_t>(status.st_size));
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t read_count = ::read(fd.get(), data.data() + done, data.size() - done);
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw io_error("read " + path.string(), errno);
        }
        if (read_count == 0) {
            throw SlotDatabaseError(SlotErrorCode::CorruptMetadata, "unexpected end of file");
        }
        done += static_cast<std::size_t>(read_count);
    }
    return data;
}

const std::array<std::uint32_t, 256>& crc32_table() {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::uint32_t value = 0; value < 256; ++value) {
            std::uint32_t current = value;
            for (int bit = 0; bit < 8; ++bit) {
                current = (current & 1U) != 0 ? 0xEDB88320U ^ (current >> 1) : current >> 1;
            }
            result[value] = current;
        }
        return result;
    }();
    return table;
}

std::uint32_t crc32_ieee(const std::uint8_t* data, std::size_t size) {
    const auto& table = crc32_table();
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t index = 0; index < size; ++index) {
        crc = table[(crc ^ data[index]) & 0xFFU] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFU;
}

std::uint32_t load_le32(const std::uint8_t* pointer) {
    return static_cast<std::uint32_t>(pointer[0]) |
           (static_cast<std::uint32_t>(pointer[1]) << 8) |
           (static_cast<std::uint32_t>(pointer[2]) << 16) |
           (static_cast<std::uint32_t>(pointer[3]) << 24);
}

std::uint64_t load_le64(const std::uint8_t* pointer) {
    std::uint64_t value = 0;
    for (int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(pointer[index]) << (8 * index);
    }
    return value;
}

void store_le32(std::uint8_t* pointer, std::uint32_t value) {
    for (int index = 0; index < 4; ++index) {
        pointer[index] = static_cast<std::uint8_t>((value >> (8 * index)) & 0xFFU);
    }
}

void store_le64(std::uint8_t* pointer, std::uint64_t value) {
    for (int index = 0; index < 8; ++index) {
        pointer[index] = static_cast<std::uint8_t>((value >> (8 * index)) & 0xFFULL);
    }
}

std::uint64_t bitmap_word_count(std::uint64_t slot_count) {
    return (slot_count + 63ULL) / 64ULL;
}

bool bitmap_get(const std::vector<std::uint64_t>& bitmap, std::uint64_t slot) {
    return (bitmap[slot >> 6] >> (slot & 63ULL)) & 1ULL;
}

void bitmap_set(std::vector<std::uint64_t>& bitmap, std::uint64_t slot) {
    bitmap[slot >> 6] |= 1ULL << (slot & 63ULL);
}

void bitmap_clear(std::vector<std::uint64_t>& bitmap, std::uint64_t slot) {
    bitmap[slot >> 6] &= ~(1ULL << (slot & 63ULL));
}

std::uint64_t bitmap_popcount(const std::vector<std::uint64_t>& bitmap) {
    std::uint64_t count = 0;
    for (const std::uint64_t word : bitmap) {
        count += static_cast<std::uint64_t>(__builtin_popcountll(word));
    }
    return count;
}

std::size_t encode_wal_record(std::vector<std::uint8_t>& buffer,
                             std::uint64_t lsn,
                             std::uint32_t type,
                             std::span<const std::uint64_t> ids) {
    const std::uint64_t count = static_cast<std::uint64_t>(ids.size());
    if (count > std::numeric_limits<std::uint32_t>::max()) {
        throw_error(SlotErrorCode::InvalidArgument, "batch is too large for WAL record");
    }
    const std::uint64_t payload_bytes = count * sizeof(std::uint64_t);
    if (payload_bytes > kMaxWalRecordSize - kWalHeaderSize - kWalCrcSize) {
        throw_error(SlotErrorCode::InvalidArgument, "WAL record exceeds maximum size");
    }

    const std::uint32_t total_size =
        static_cast<std::uint32_t>(kWalHeaderSize + payload_bytes + kWalCrcSize);
    buffer.assign(total_size, 0);

    store_le32(buffer.data() + 0, total_size);
    store_le32(buffer.data() + 4, kWalMagic);
    store_le64(buffer.data() + 8, lsn);
    store_le32(buffer.data() + 16, type);
    store_le32(buffer.data() + 20, static_cast<std::uint32_t>(count));
    store_le64(buffer.data() + 24, payload_bytes);
    store_le32(buffer.data() + 32, 0);
    store_le32(buffer.data() + 36, 0);

    for (std::size_t index = 0; index < ids.size(); ++index) {
        store_le64(buffer.data() + kWalHeaderSize + index * sizeof(std::uint64_t), ids[index]);
    }

    const std::uint32_t crc = crc32_ieee(buffer.data(), total_size - kWalCrcSize);
    store_le32(buffer.data() + total_size - kWalCrcSize, crc);
    return total_size;
}

void encode_meta(std::vector<std::uint8_t>& image, std::uint64_t slot_count) {
    image.assign(kMetaSize, 0);
    std::memcpy(image.data(), kMetaMagic.data(), kMetaMagic.size());
    store_le32(image.data() + 8, kFormatVersion);
    store_le32(image.data() + 12, static_cast<std::uint32_t>(kMetaSize));
    store_le64(image.data() + 16, slot_count);
    store_le32(image.data() + 24, 0);
    store_le32(image.data() + 28, 0);
    const std::uint32_t crc = crc32_ieee(image.data(), 60);
    store_le32(image.data() + 60, crc);
}

bool decode_meta(const std::vector<std::uint8_t>& image, std::uint64_t& slot_count) {
    if (image.size() != kMetaSize) {
        return false;
    }
    if (std::memcmp(image.data(), kMetaMagic.data(), kMetaMagic.size()) != 0) {
        return false;
    }
    if (load_le32(image.data() + 8) != kFormatVersion ||
        load_le32(image.data() + 12) != kMetaSize) {
        return false;
    }
    if (crc32_ieee(image.data(), 60) != load_le32(image.data() + 60)) {
        return false;
    }
    slot_count = load_le64(image.data() + 16);
    return slot_count > 0 && slot_count <= kMaxSlotCount;
}

} // namespace

SlotDatabaseError::SlotDatabaseError(SlotErrorCode code, const std::string& message)
    : std::runtime_error(message), code_(code) {}

const char* slot_error_name(SlotErrorCode code) noexcept {
    switch (code) {
    case SlotErrorCode::Success: return "success";
    case SlotErrorCode::InvalidArgument: return "invalid_argument";
    case SlotErrorCode::SlotExhausted: return "slot_exhausted";
    case SlotErrorCode::SlotNotAllocated: return "slot_not_allocated";
    case SlotErrorCode::SlotAlreadyAllocated: return "slot_already_allocated";
    case SlotErrorCode::DatabaseInUse: return "database_in_use";
    case SlotErrorCode::CorruptMetadata: return "corrupt_metadata";
    case SlotErrorCode::CorruptWal: return "corrupt_wal";
    case SlotErrorCode::IoError: return "io_error";
    case SlotErrorCode::VersionMismatch: return "version_mismatch";
    case SlotErrorCode::SlotCountMismatch: return "slot_count_mismatch";
    case SlotErrorCode::CheckpointFailed: return "checkpoint_failed";
    }
    return "unknown";
}

std::unique_ptr<SlotDatabase> SlotDatabase::open(Config config) {
    if (config.directory.empty()) {
        throw SlotDatabaseError(SlotErrorCode::InvalidArgument, "config.directory is empty");
    }
    if (config.slot_count > kMaxSlotCount) {
        throw SlotDatabaseError(SlotErrorCode::InvalidArgument, "slot_count is outside supported range");
    }

    std::error_code filesystem_error;
    std::filesystem::create_directories(config.directory, filesystem_error);
    if (filesystem_error) {
        throw SlotDatabaseError(SlotErrorCode::IoError,
                                "create database directory failed: " + filesystem_error.message());
    }

    auto database = std::unique_ptr<SlotDatabase>(new SlotDatabase());
    database->config_ = std::move(config);
    database->initialize_after_open();

    if (database->config_.checkpoint_thread_interval.count() > 0) {
        database->start_periodic_checkpoint(database->config_.checkpoint_thread_interval);
    }
    return database;
}

SlotDatabase::~SlotDatabase() {
    try {
        close();
    } catch (...) {
    }
}

void SlotDatabase::initialize_after_open() {
    directory_fd_ = open_file(config_.directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    const int lock_descriptor = open_file(config_.directory / kLockFileName,
                                           O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (::flock(lock_descriptor, LOCK_EX | LOCK_NB) != 0) {
        const int error_number = errno;
        ::close(lock_descriptor);
        if (error_number == EWOULDBLOCK || error_number == EAGAIN) {
            throw SlotDatabaseError(SlotErrorCode::DatabaseInUse,
                                    "another SlotDatabase owns this directory");
        }
        throw io_error("acquire database lock", error_number);
    }
    lock_fd_ = lock_descriptor;

    ::unlink((config_.directory / kCheckpointTempFileName).c_str());
    ::unlink((config_.directory / kWalCompactTempFileName).c_str());

    load_or_create_meta();
    const bool checkpoint_loaded = load_checkpoint();
    if (!checkpoint_loaded) {
        bitmap_.assign(bitmap_word_count(slot_count_), 0);
    }

    wal_fd_ = open_file(config_.directory / kWalFileName,
                        O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    replay_wal(checkpoint_loaded ? recovery_report_.checkpoint_last_lsn : 0);
    rebuild_free_stack();

    recovery_report_.recovered_allocated = allocated_count_;
    recovery_report_.recovered_free = slot_count_ - allocated_count_;
}

void SlotDatabase::load_or_create_meta() {
    const std::filesystem::path meta_path = config_.directory / kMetaFileName;
    if (std::filesystem::exists(meta_path)) {
        const std::vector<std::uint8_t> image = read_whole_file(meta_path, kMetaSize);
        std::uint64_t persisted_count = 0;
        if (!decode_meta(image, persisted_count)) {
            throw SlotDatabaseError(SlotErrorCode::CorruptMetadata, "invalid pslot.meta");
        }
        if (config_.slot_count != 0 && persisted_count != config_.slot_count) {
            throw SlotDatabaseError(SlotErrorCode::SlotCountMismatch,
                                    "configured slot count does not match persisted metadata");
        }
        slot_count_ = persisted_count;
        return;
    }

    if (config_.slot_count == 0) {
        throw SlotDatabaseError(SlotErrorCode::InvalidArgument,
                                "slot_count is required when creating a new database");
    }

    slot_count_ = config_.slot_count;
    std::vector<std::uint8_t> image;
    encode_meta(image, slot_count_);
    FileDescriptorGuard meta_fd(open_file(meta_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644));
    write_all(meta_fd.get(), image.data(), image.size());
    if (::fdatasync(meta_fd.get()) != 0) {
        throw io_error("sync meta", errno);
    }
    if (::fsync(directory_fd_) != 0) {
        throw io_error("sync directory after meta creation", errno);
    }
}

bool SlotDatabase::load_checkpoint() {
    const std::filesystem::path checkpoint_path = config_.directory / kCheckpointFileName;
    if (!std::filesystem::exists(checkpoint_path)) {
        return false;
    }

    const std::uint64_t expected_bitmap_bytes = bitmap_word_count(slot_count_) * 8ULL;
    std::vector<std::uint8_t> image;
    try {
        image = read_whole_file(checkpoint_path, kCheckpointHeaderSize + expected_bitmap_bytes + 64);
    } catch (const SlotDatabaseError& error) {
        if (error.code() == SlotErrorCode::CorruptMetadata) {
            return false;
        }
        throw;
    }

    if (image.size() != kCheckpointHeaderSize + expected_bitmap_bytes) {
        return false;
    }
    if (std::memcmp(image.data(), kCheckpointMagic.data(), kCheckpointMagic.size()) != 0) {
        return false;
    }
    if (load_le32(image.data() + 8) != kFormatVersion ||
        load_le32(image.data() + 12) != kCheckpointHeaderSize) {
        return false;
    }

    const std::uint64_t sequence = load_le64(image.data() + 16);
    const std::uint64_t last_lsn = load_le64(image.data() + 24);
    const std::uint64_t checkpoint_slot_count = load_le64(image.data() + 32);
    const std::uint64_t checkpoint_allocated = load_le64(image.data() + 40);
    const std::uint64_t bitmap_bytes = load_le64(image.data() + 48);
    const std::uint32_t stored_bitmap_crc = load_le32(image.data() + 80);
    const std::uint32_t stored_header_crc = load_le32(image.data() + 84);

    if (checkpoint_slot_count != slot_count_ || bitmap_bytes != expected_bitmap_bytes ||
        checkpoint_allocated > slot_count_ || sequence == 0) {
        return false;
    }
    if (crc32_ieee(image.data(), 84) != stored_header_crc) {
        return false;
    }
    if (crc32_ieee(image.data() + kCheckpointHeaderSize,
                   static_cast<std::size_t>(bitmap_bytes)) != stored_bitmap_crc) {
        return false;
    }

    bitmap_.assign(bitmap_word_count(slot_count_), 0);
    for (std::uint64_t word = 0; word < bitmap_.size(); ++word) {
        bitmap_[static_cast<std::size_t>(word)] =
            load_le64(image.data() + kCheckpointHeaderSize + word * 8ULL);
    }

    checkpoint_sequence_ = sequence;
    recovery_report_.checkpoint_loaded = true;
    recovery_report_.checkpoint_sequence = sequence;
    recovery_report_.checkpoint_last_lsn = last_lsn;
    return true;
}

void SlotDatabase::replay_wal(std::uint64_t checkpoint_last_lsn) {
    struct stat status{};
    if (::fstat(wal_fd_, &status) != 0) {
        throw io_error("fstat WAL", errno);
    }
    const std::uint64_t file_size = static_cast<std::uint64_t>(status.st_size);

    std::uint64_t offset = 0;
    std::uint64_t good_offset = 0;
    std::uint64_t maximum_lsn = checkpoint_last_lsn;

    while (offset < file_size) {
        std::uint8_t length_bytes[4]{};
        const ssize_t length_read = ::pread(wal_fd_, length_bytes, sizeof(length_bytes),
                                           static_cast<off_t>(offset));
        if (length_read == 0) {
            break;
        }
        if (length_read < 0) {
            throw io_error("read WAL length", errno);
        }
        if (length_read != static_cast<ssize_t>(sizeof(length_bytes))) {
            break;
        }

        const std::uint32_t total_size = load_le32(length_bytes);
        if (total_size < kWalHeaderSize + kWalCrcSize || total_size > kMaxWalRecordSize ||
            offset + total_size > file_size) {
            break;
        }

        std::vector<std::uint8_t> record(static_cast<std::size_t>(total_size));
        read_all_at(wal_fd_, record.data(), record.size(), offset);

        if (load_le32(record.data() + 4) != kWalMagic) {
            break;
        }
        const std::uint64_t lsn = load_le64(record.data() + 8);
        const std::uint32_t type = load_le32(record.data() + 16);
        const std::uint32_t count = load_le32(record.data() + 20);
        const std::uint64_t payload_bytes = load_le64(record.data() + 24);
        if (payload_bytes != static_cast<std::uint64_t>(count) * sizeof(std::uint64_t) ||
            total_size != kWalHeaderSize + static_cast<std::uint32_t>(payload_bytes) + kWalCrcSize) {
            break;
        }

        const std::uint32_t stored_crc = load_le32(record.data() + total_size - kWalCrcSize);
        if (crc32_ieee(record.data(), total_size - kWalCrcSize) != stored_crc) {
            break;
        }

        ++recovery_report_.wal_records_scanned;
        if (lsn <= checkpoint_last_lsn) {
            ++recovery_report_.wal_records_skipped;
        } else {
            if (type != kRecordAllocate && type != kRecordRelease) {
                throw SlotDatabaseError(SlotErrorCode::CorruptWal, "unknown WAL record type");
            }
            for (std::uint32_t index = 0; index < count; ++index) {
                const std::uint64_t slot =
                    load_le64(record.data() + kWalHeaderSize +
                              static_cast<std::size_t>(index) * sizeof(std::uint64_t));
                if (slot >= slot_count_) {
                    throw SlotDatabaseError(SlotErrorCode::CorruptWal, "WAL slot id is out of range");
                }
                if (type == kRecordAllocate) {
                    bitmap_set(bitmap_, slot);
                } else {
                    bitmap_clear(bitmap_, slot);
                }
            }
            ++recovery_report_.wal_records_replayed;
        }

        maximum_lsn = std::max(maximum_lsn, lsn);
        good_offset = offset + total_size;
        offset = good_offset;
    }

    if (good_offset < file_size) {
        recovery_report_.torn_bytes_truncated = file_size - good_offset;
        if (::ftruncate(wal_fd_, static_cast<off_t>(good_offset)) != 0) {
            throw io_error("truncate torn WAL tail", errno);
        }
        if (::fdatasync(wal_fd_) != 0) {
            throw io_error("sync truncated WAL", errno);
        }
    }

    wal_bytes_ = good_offset;
    next_lsn_ = maximum_lsn + 1;
    allocated_count_ = bitmap_popcount(bitmap_);
}

void SlotDatabase::rebuild_free_stack() {
    free_stack_.clear();
    free_stack_.reserve(static_cast<std::size_t>(slot_count_ - allocated_count_));
    for (std::uint64_t slot = 0; slot < slot_count_; ++slot) {
        if (!bitmap_get(bitmap_, slot)) {
            free_stack_.push_back(slot);
        }
    }
}

std::uint64_t SlotDatabase::append_wal_record_locked(
        std::uint32_t type, std::span<const std::uint64_t> ids) {
    const std::uint64_t lsn = next_lsn_;
    const std::size_t record_size = encode_wal_record(record_buffer_, lsn, type, ids);
    write_all(wal_fd_, record_buffer_.data(), record_size);
    if (config_.fsync_wal_each_commit && ::fdatasync(wal_fd_) != 0) {
        throw io_error("sync WAL commit", errno);
    }
    wal_bytes_ += record_size;
    next_lsn_ = lsn + 1;
    return lsn;
}

bool SlotDatabase::note_mutation_and_checkpoint_locked() {
    ++records_since_checkpoint_;
    return config_.checkpoint_every_records != 0 &&
           records_since_checkpoint_ >= config_.checkpoint_every_records;
}

void SlotDatabase::maybe_auto_checkpoint(bool due) {
    if (!due) {
        return;
    }
    try {
        checkpoint();
    } catch (const std::exception&) {
        // A checkpoint is a durability optimization; the WAL remains authoritative.
    }
}

std::uint64_t SlotDatabase::allocate() {
    std::uint64_t slot = 0;
    bool checkpoint_due = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            throw SlotDatabaseError(SlotErrorCode::IoError, "SlotDatabase is closed");
        }
        if (free_stack_.empty()) {
            throw SlotDatabaseError(SlotErrorCode::SlotExhausted, "slot pool is exhausted");
        }

        slot = free_stack_.back();
        free_stack_.pop_back();
        try {
            const std::span<const std::uint64_t> ids{&slot, 1};
            append_wal_record_locked(kRecordAllocate, ids);
        } catch (...) {
            free_stack_.push_back(slot);
            throw;
        }

        bitmap_set(bitmap_, slot);
        ++allocated_count_;
        checkpoint_due = note_mutation_and_checkpoint_locked();
    }
    maybe_auto_checkpoint(checkpoint_due);
    return slot;
}

std::vector<std::uint64_t> SlotDatabase::allocate_batch(std::uint64_t count) {
    if (count == 0) {
        return {};
    }
    if (count > slot_count_) {
        throw SlotDatabaseError(SlotErrorCode::InvalidArgument, "batch count exceeds pool size");
    }

    std::vector<std::uint64_t> ids;
    ids.reserve(static_cast<std::size_t>(count));
    bool checkpoint_due = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            throw SlotDatabaseError(SlotErrorCode::IoError, "SlotDatabase is closed");
        }
        if (count > free_stack_.size()) {
            throw SlotDatabaseError(SlotErrorCode::SlotExhausted, "not enough free slots for batch");
        }

        for (std::uint64_t index = 0; index < count; ++index) {
            ids.push_back(free_stack_.back());
            free_stack_.pop_back();
        }
        std::reverse(ids.begin(), ids.end());

        try {
            append_wal_record_locked(kRecordAllocate, std::span<const std::uint64_t>(ids));
        } catch (...) {
            for (const std::uint64_t slot : ids) {
                free_stack_.push_back(slot);
            }
            throw;
        }

        for (const std::uint64_t slot : ids) {
            bitmap_set(bitmap_, slot);
        }
        allocated_count_ += count;
        checkpoint_due = note_mutation_and_checkpoint_locked();
    }
    maybe_auto_checkpoint(checkpoint_due);
    return ids;
}

void SlotDatabase::release(std::uint64_t slot) {
    release_batch(std::span<const std::uint64_t>{&slot, 1});
}

std::size_t SlotDatabase::release_batch(std::span<const std::uint64_t> slots) {
    if (slots.empty()) {
        return 0;
    }
    if (slots.size() > static_cast<std::size_t>(slot_count_)) {
        throw SlotDatabaseError(SlotErrorCode::InvalidArgument, "release batch exceeds pool size");
    }

    std::vector<std::uint64_t> sorted_ids;
    if (slots.size() > 1) {
        sorted_ids.assign(slots.begin(), slots.end());
        std::sort(sorted_ids.begin(), sorted_ids.end());
        for (std::size_t index = 1; index < sorted_ids.size(); ++index) {
            if (sorted_ids[index] == sorted_ids[index - 1]) {
                throw SlotDatabaseError(SlotErrorCode::InvalidArgument,
                                         "release batch contains duplicate slot ids");
            }
        }
    }

    bool checkpoint_due = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            throw SlotDatabaseError(SlotErrorCode::IoError, "SlotDatabase is closed");
        }

        for (const std::uint64_t slot : slots) {
            if (slot >= slot_count_) {
                throw SlotDatabaseError(SlotErrorCode::InvalidArgument, "slot id is out of range");
            }
            if (!bitmap_get(bitmap_, slot)) {
                throw SlotDatabaseError(SlotErrorCode::SlotNotAllocated,
                                        "attempted to release a free slot");
            }
        }

        try {
            append_wal_record_locked(kRecordRelease, slots);
        } catch (...) {
            throw;
        }

        for (const std::uint64_t slot : slots) {
            bitmap_clear(bitmap_, slot);
            free_stack_.push_back(slot);
        }
        allocated_count_ -= static_cast<std::uint64_t>(slots.size());
        checkpoint_due = note_mutation_and_checkpoint_locked();
    }
    maybe_auto_checkpoint(checkpoint_due);
    return slots.size();
}

void SlotDatabase::write_checkpoint_file(const CheckpointSnapshot& snapshot) {
    const std::filesystem::path temp_path = config_.directory / kCheckpointTempFileName;
    const std::filesystem::path final_path = config_.directory / kCheckpointFileName;

    std::vector<std::uint8_t> image(kCheckpointHeaderSize + snapshot.bitmap.size() * 8ULL, 0);
    std::memcpy(image.data(), kCheckpointMagic.data(), kCheckpointMagic.size());
    store_le32(image.data() + 8, kFormatVersion);
    store_le32(image.data() + 12, static_cast<std::uint32_t>(kCheckpointHeaderSize));
    store_le64(image.data() + 16, snapshot.sequence);
    store_le64(image.data() + 24, snapshot.last_lsn);
    store_le64(image.data() + 32, slot_count_);
    store_le64(image.data() + 40, snapshot.allocated_count);
    store_le64(image.data() + 48, snapshot.bitmap.size() * 8ULL);

    for (std::size_t word = 0; word < snapshot.bitmap.size(); ++word) {
        store_le64(image.data() + kCheckpointHeaderSize + word * 8, snapshot.bitmap[word]);
    }

    const std::uint32_t bitmap_crc =
        crc32_ieee(image.data() + kCheckpointHeaderSize, snapshot.bitmap.size() * 8ULL);
    store_le32(image.data() + 80, bitmap_crc);
    const std::uint32_t header_crc = crc32_ieee(image.data(), 84);
    store_le32(image.data() + 84, header_crc);

    FileDescriptorGuard temp_fd(open_file(temp_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));
    write_all(temp_fd.get(), image.data(), image.size());
    if (::fdatasync(temp_fd.get()) != 0) {
        throw io_error("sync checkpoint temporary file", errno);
    }
    if (::close(temp_fd.release()) != 0) {
        throw io_error("close checkpoint temporary file", errno);
    }

    if (::rename(temp_path.c_str(), final_path.c_str()) != 0) {
        throw io_error("publish checkpoint", errno);
    }
    if (::fsync(directory_fd_) != 0) {
        throw io_error("sync checkpoint directory", errno);
    }
}

void SlotDatabase::compact_wal_after_checkpoint(const CheckpointSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || wal_fd_ < 0) {
        return;
    }

    if (wal_bytes_ == snapshot.wal_end_offset) {
        if (::ftruncate(wal_fd_, 0) != 0) {
            throw io_error("truncate checkpointed WAL", errno);
        }
        if (::fdatasync(wal_fd_) != 0) {
            throw io_error("sync truncated checkpointed WAL", errno);
        }
        wal_bytes_ = 0;
        return;
    }

    if (wal_bytes_ < snapshot.wal_end_offset) {
        throw SlotDatabaseError(SlotErrorCode::CorruptWal, "WAL offset moved backwards");
    }

    const std::uint64_t tail_size = wal_bytes_ - snapshot.wal_end_offset;
    std::vector<std::uint8_t> tail(static_cast<std::size_t>(tail_size));
    read_all_at(wal_fd_, tail.data(), tail.size(), snapshot.wal_end_offset);

    const std::filesystem::path compact_path = config_.directory / kWalCompactTempFileName;
    const std::filesystem::path wal_path = config_.directory / kWalFileName;
    {
        FileDescriptorGuard compact_fd(open_file(compact_path,
                                                 O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644));
        write_all(compact_fd.get(), tail.data(), tail.size());
        if (::fdatasync(compact_fd.get()) != 0) {
            throw io_error("sync compacted WAL", errno);
        }
    }

    if (::rename(compact_path.c_str(), wal_path.c_str()) != 0) {
        throw io_error("publish compacted WAL", errno);
    }
    if (::fsync(directory_fd_) != 0) {
        throw io_error("sync WAL compaction directory", errno);
    }

    if (::close(wal_fd_) != 0) {
        wal_fd_ = -1;
        throw io_error("close old WAL", errno);
    }
    wal_fd_ = -1;
    wal_fd_ = open_file(wal_path, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    wal_bytes_ = tail_size;
}

void SlotDatabase::checkpoint() {
    std::lock_guard<std::mutex> checkpoint_lock(checkpoint_mutex_);

    CheckpointSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            throw SlotDatabaseError(SlotErrorCode::IoError, "SlotDatabase is closed");
        }
        snapshot.sequence = checkpoint_sequence_ + 1;
        snapshot.last_lsn = next_lsn_ - 1;
        snapshot.wal_end_offset = wal_bytes_;
        snapshot.allocated_count = allocated_count_;
        snapshot.bitmap = bitmap_;
    }

    write_checkpoint_file(snapshot);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        checkpoint_sequence_ = snapshot.sequence;
        records_since_checkpoint_ = 0;
    }

    compact_wal_after_checkpoint(snapshot);
}

void SlotDatabase::sync_wal() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
        throw SlotDatabaseError(SlotErrorCode::IoError, "SlotDatabase is closed");
    }
    if (wal_fd_ >= 0 && ::fdatasync(wal_fd_) != 0) {
        throw io_error("sync WAL", errno);
    }
}

void SlotDatabase::start_periodic_checkpoint(std::chrono::milliseconds interval) {
    if (interval.count() <= 0) {
        throw SlotDatabaseError(SlotErrorCode::InvalidArgument, "checkpoint interval must be positive");
    }
    if (checkpoint_thread_running_.exchange(true)) {
        throw SlotDatabaseError(SlotErrorCode::InvalidArgument, "periodic checkpoint already running");
    }

    checkpoint_thread_ = std::thread([this, interval] {
        while (checkpoint_thread_running_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> wait_lock(checkpoint_wait_mutex_);
            checkpoint_cv_.wait_for(wait_lock, interval, [this] {
                return !checkpoint_thread_running_.load(std::memory_order_acquire);
            });
            if (!checkpoint_thread_running_.load(std::memory_order_acquire)) {
                break;
            }
            try {
                checkpoint();
            } catch (const std::exception&) {
                // The next interval retries; WAL recovery remains authoritative.
            }
        }
    });
}

void SlotDatabase::stop_periodic_checkpoint() {
    if (!checkpoint_thread_running_.exchange(false)) {
        return;
    }
    {
        std::lock_guard<std::mutex> wait_lock(checkpoint_wait_mutex_);
        checkpoint_cv_.notify_all();
    }
    if (checkpoint_thread_.joinable()) {
        checkpoint_thread_.join();
    }
}

std::uint64_t SlotDatabase::slot_count() const noexcept {
    return slot_count_;
}

std::uint64_t SlotDatabase::allocated_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return allocated_count_;
}

std::uint64_t SlotDatabase::free_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_count_ - allocated_count_;
}

bool SlotDatabase::is_allocated(std::uint64_t slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot >= slot_count_) {
        throw SlotDatabaseError(SlotErrorCode::InvalidArgument, "slot id is out of range");
    }
    return bitmap_get(bitmap_, slot);
}

std::vector<std::uint64_t> SlotDatabase::allocated_slots() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::uint64_t> result;
    result.reserve(static_cast<std::size_t>(allocated_count_));
    for (std::uint64_t slot = 0; slot < slot_count_; ++slot) {
        if (bitmap_get(bitmap_, slot)) {
            result.push_back(slot);
        }
    }
    return result;
}

IntegrityReport SlotDatabase::verify_integrity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    IntegrityReport report;
    report.slot_count = slot_count_;
    report.bitmap_popcount = bitmap_popcount(bitmap_);
    report.allocated_count = allocated_count_;
    report.free_stack_size = static_cast<std::uint64_t>(free_stack_.size());
    report.expected_free = slot_count_ - report.bitmap_popcount;

    bool valid = report.bitmap_popcount == allocated_count_ &&
                 report.free_stack_size == report.expected_free;

    if (valid) {
        std::vector<std::uint8_t> seen(static_cast<std::size_t>(slot_count_), 0);
        for (const std::uint64_t slot : free_stack_) {
            if (slot >= slot_count_ || bitmap_get(bitmap_, slot) || seen[slot] != 0) {
                valid = false;
                break;
            }
            seen[slot] = 1;
        }
    }

    report.ok = valid;
    return report;
}

const RecoveryReport& SlotDatabase::recovery_report() const noexcept {
    return recovery_report_;
}

void SlotDatabase::close() {
    stop_periodic_checkpoint();

    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
        return;
    }
    closed_ = true;

    if (wal_fd_ >= 0) {
        (void)::fsync(wal_fd_);
        if (::close(wal_fd_) != 0) {
            wal_fd_ = -1;
            throw io_error("close WAL", errno);
        }
        wal_fd_ = -1;
    }
    if (directory_fd_ >= 0) {
        if (::close(directory_fd_) != 0) {
            directory_fd_ = -1;
            throw io_error("close directory", errno);
        }
        directory_fd_ = -1;
    }
    if (lock_fd_ >= 0) {
        (void)::flock(lock_fd_, LOCK_UN);
        if (::close(lock_fd_) != 0) {
            lock_fd_ = -1;
            throw io_error("close lock", errno);
        }
        lock_fd_ = -1;
    }
}

} // namespace pslot
