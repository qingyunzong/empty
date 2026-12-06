#ifndef PNFS_LAYOUT_STATE_MACHINE_HPP
#define PNFS_LAYOUT_STATE_MACHINE_HPP

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pnfs {

using ClientId = std::string;
using FileHandle = std::string;
using TokenId = std::string;

constexpr uint32_t kInitialStateSeqid = 1;
constexpr uint64_t kDefaultRecallTimeoutMs = 5000;

struct Range {
    uint64_t offset = 0;
    uint64_t length = 0;

    bool valid() const noexcept;
    uint64_t end() const noexcept;
    bool overlaps(const Range& other) const noexcept;
    bool contains(const Range& other) const noexcept;
    bool touches(const Range& other) const noexcept;
};

std::vector<Range> mergeIntervals(std::vector<Range> ranges);
std::vector<Range> subtractInterval(const Range& source, const Range& removed);
std::optional<Range> intersectIntervals(const Range& left, const Range& right);

enum class IoMode : uint32_t {
    Read = 1,
    Rw = 2,
    Any = 3,
};

enum class NfsStatus : int {
    Ok = 0,
    InvalidArgument = 22,
    BadHandle = 10001,
    StaleStateid = 10023,
    OldStateid = 10024,
    BadStateid = 10025,
    BadSequence = 10026,
    LayoutTryLater = 10058,
    LayoutUnavailable = 10059,
    NoMatchingLayout = 10060,
    RecallConflict = 10061,
    SequenceMisordered = 10063,
    Expired = 10038,
};

const char* statusName(NfsStatus status) noexcept;

struct StateId {
    uint32_t seqid = 0;
    std::array<uint8_t, 12> other{};

    bool operator==(const StateId& rhs) const noexcept;
    bool operator!=(const StateId& rhs) const noexcept;
};

struct Config {
    uint64_t recall_timeout_ms = kDefaultRecallTimeoutMs;
    std::string data_server_id = "ds-primary";
};

struct FileMetadata {
    uint64_t size = 0;
};

struct DataServerToken {
    TokenId id;
    std::string data_server_id;
    ClientId client_id;
    FileHandle file_handle;
    uint64_t issued_at_ms = 0;
    bool valid = true;
    uint64_t revoked_at_ms = 0;
    std::string revoke_reason;
};

struct LayoutSegment {
    uint64_t id = 0;
    ClientId client_id;
    FileHandle file_handle;
    IoMode mode = IoMode::Read;
    Range range;
    StateId state_id;
    bool return_on_close = false;
    bool active = true;
    uint64_t created_at_ms = 0;
    TokenId ds_token_id;
    uint64_t recall_id = 0;
};

enum class RecallState : uint8_t {
    Pending = 0,
    Delivered = 1,
    Completed = 2,
    Reconciled = 3,
    Fenced = 4,
};

const char* recallStateName(RecallState state) noexcept;

struct LayoutRecallEvent {
    uint64_t event_seq = 0;
    uint64_t recall_id = 0;
    ClientId client_id;
    FileHandle file_handle;
    IoMode mode = IoMode::Read;
    Range range;
    StateId state_id;
    StateId target_state_id;
    uint64_t issued_at_ms = 0;
    uint64_t deadline_ms = 0;
    std::string reason;
    ClientId conflicting_client_id;
};

struct RecallRecord {
    uint64_t id = 0;
    uint64_t callback_sequence = 0;
    uint64_t segment_id = 0;
    ClientId victim_client;
    FileHandle file_handle;
    IoMode mode = IoMode::Read;
    Range range;
    StateId state_id;
    StateId target_state_id;
    uint64_t issued_at_ms = 0;
    uint64_t deadline_ms = 0;
    uint64_t delivered_at_ms = 0;
    uint64_t completed_at_ms = 0;
    RecallState state = RecallState::Pending;
    std::string reason;
    ClientId conflicting_client_id;
    std::vector<TokenId> revoked_token_ids;
};

struct FenceEvent {
    uint64_t id = 0;
    uint64_t at_ms = 0;
    ClientId client_id;
    FileHandle file_handle;
    uint64_t recall_id = 0;
    std::string reason;
    std::vector<TokenId> revoked_token_ids;
};

struct CommitRecord {
    uint64_t id = 0;
    ClientId client_id;
    FileHandle file_handle;
    uint32_t state_seqid = 0;
    uint64_t last_write_offset = 0;
    uint64_t previous_size = 0;
    uint64_t new_size = 0;
    uint64_t at_ms = 0;
};

struct LayoutGetRequest {
    ClientId client_id;
    FileHandle file_handle;
    IoMode mode = IoMode::Read;
    Range range;
    bool return_on_close = false;
    StateId observed_state_id;
    uint64_t request_id = 0;
    uint64_t now_ms = 0;
};

struct LayoutGetResult {
    NfsStatus status = NfsStatus::Ok;
    std::string error;
    std::vector<LayoutSegment> layouts;
    std::vector<LayoutRecallEvent> callbacks;
};

struct LayoutReturnRequest {
    ClientId client_id;
    FileHandle file_handle;
    StateId state_id;
    bool partial = false;
    Range range;
    uint64_t recall_id = 0;
    uint64_t request_id = 0;
    uint64_t now_ms = 0;
};

struct LayoutReturnResult {
    NfsStatus status = NfsStatus::Ok;
    std::string error;
    std::vector<LayoutSegment> remaining;
    StateId current_state_id;
    uint64_t completed_recall_id = 0;
};

struct LayoutCommitRequest {
    ClientId client_id;
    FileHandle file_handle;
    StateId state_id;
    uint64_t last_write_offset = 0;
    TokenId ds_token_id;
    uint64_t now_ms = 0;
};

struct LayoutCommitResult {
    NfsStatus status = NfsStatus::Ok;
    std::string error;
    uint64_t commit_id = 0;
    uint64_t previous_size = 0;
    uint64_t file_size = 0;
    StateId state_id;
};

struct LayoutRecallRequest {
    ClientId client_id;
    FileHandle file_handle;
    IoMode mode = IoMode::Any;
    Range range;
    std::string reason;
    uint64_t now_ms = 0;
};

struct RecallOutcome {
    NfsStatus status = NfsStatus::Ok;
    std::string error;
    std::vector<LayoutRecallEvent> callbacks;
};

struct FenceResult {
    NfsStatus status = NfsStatus::Ok;
    std::string error;
    std::optional<FenceEvent> event;
};

class PnfsLayoutCoordinator {
public:
    class Impl;

    explicit PnfsLayoutCoordinator(Config config = {});
    ~PnfsLayoutCoordinator();

    PnfsLayoutCoordinator(const PnfsLayoutCoordinator&) = delete;
    PnfsLayoutCoordinator& operator=(const PnfsLayoutCoordinator&) = delete;

    void registerFile(const FileHandle& file_handle, uint64_t size = 0);

    LayoutGetResult layoutGet(const LayoutGetRequest& request);
    LayoutReturnResult layoutReturn(const LayoutReturnRequest& request);
    LayoutCommitResult layoutCommit(const LayoutCommitRequest& request);
    RecallOutcome requestLayoutRecall(const LayoutRecallRequest& request);
    LayoutReturnResult closeFile(const ClientId& client_id,
                                 const FileHandle& file_handle,
                                 uint64_t now_ms);

    NfsStatus deliverCallback(uint64_t recall_id, uint64_t now_ms);
    NfsStatus reportCallbackResult(uint64_t recall_id,
                                   NfsStatus callback_status,
                                   uint64_t now_ms);
    uint64_t expireRecalls(uint64_t now_ms);
    FenceResult disconnectClient(const ClientId& client_id,
                                 uint64_t now_ms,
                                 const std::string& reason = "client-disconnect");

    std::vector<LayoutRecallEvent> drainCallbackEvents();

    std::vector<LayoutSegment> layouts(const ClientId& client_id,
                                       const FileHandle& file_handle) const;
    std::vector<LayoutSegment> layoutsForFile(const FileHandle& file_handle) const;
    std::vector<LayoutSegment> allLayouts() const;
    std::vector<RecallRecord> recalls() const;
    std::optional<RecallRecord> recall(uint64_t recall_id) const;
    std::vector<FenceEvent> fenceEvents() const;
    std::vector<CommitRecord> commits() const;
    std::optional<DataServerToken> token(const TokenId& token_id) const;
    uint64_t fileSize(const FileHandle& file_handle) const;
    bool isClientFenced(const ClientId& client_id) const;
    const Config& config() const;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace pnfs

#endif // PNFS_LAYOUT_STATE_MACHINE_HPP
