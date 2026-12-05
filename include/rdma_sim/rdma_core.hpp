#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rdma_sim {

constexpr uint32_t IBV_ACCESS_LOCAL_WRITE = 1U << 0;
constexpr uint32_t IBV_ACCESS_REMOTE_WRITE = 1U << 1;
constexpr uint32_t IBV_ACCESS_REMOTE_READ = 1U << 2;
constexpr uint32_t IBV_ACCESS_REMOTE_ATOMIC = 1U << 3;

constexpr uint32_t IBV_SEND_SIGNALED = 1U << 0;

using AccessFlags = uint32_t;
using PdId = uint32_t;
using MrId = uint32_t;
using Key = uint32_t;

constexpr PdId kInvalidPdId = 0;
constexpr MrId kInvalidMrId = 0;
constexpr Key kInvalidKey = 0;

enum WcStatus : int {
    WC_SUCCESS = 0,
    WC_LOC_LEN_ERR = 1,
    WC_LOC_QP_OP_ERR = 2,
    WC_LOC_EEC_OP_ERR = 3,
    WC_LOC_PROT_ERR = 4,
    WC_WR_FLUSH_ERR = 5,
    WC_REM_ACCESS_ERR = 6,
    WC_REM_OP_ERR = 7,
    WC_RETRY_EXC_ERR = 8,
    WC_RNR_RETRY_EXC_ERR = 9,
    WC_LOC_RDD_VIOL_ERR = 10,
    WC_REM_INV_REQ_ERR = 11,
    WC_BAD_RESP_ERR = 12,
    WC_LOC_ACCESS_ERR = 13
};

constexpr WcStatus WC_REMOTE_ACCESS_ERR = WC_REM_ACCESS_ERR;
constexpr WcStatus WC_FLUSH_ERROR = WC_WR_FLUSH_ERR;
constexpr WcStatus WC_LOCAL_PROTECTION_ERR = WC_LOC_PROT_ERR;

enum class WcOpcode : uint8_t {
    Send,
    Recv,
    RdmaWrite,
    RdmaWriteWithImm,
    RdmaRead,
    AtomicCas,
    RecvRdmaWithImm,
    Flush
};

enum class QpState : uint8_t {
    Reset = 0,
    Init = 1,
    Rtr = 2,
    Rts = 3,
    Sqe = 4,
    Err = 5
};

inline const char* wc_status_name(WcStatus status) {
    switch (status) {
    case WC_SUCCESS: return "WC_SUCCESS";
    case WC_LOC_LEN_ERR: return "WC_LOC_LEN_ERR";
    case WC_LOC_QP_OP_ERR: return "WC_LOC_QP_OP_ERR";
    case WC_LOC_EEC_OP_ERR: return "WC_LOC_EEC_OP_ERR";
    case WC_LOC_PROT_ERR: return "WC_LOC_PROT_ERR";
    case WC_WR_FLUSH_ERR: return "WC_WR_FLUSH_ERR";
    case WC_REM_ACCESS_ERR: return "WC_REM_ACCESS_ERR";
    case WC_REM_OP_ERR: return "WC_REM_OP_ERR";
    case WC_RETRY_EXC_ERR: return "WC_RETRY_EXC_ERR";
    case WC_RNR_RETRY_EXC_ERR: return "WC_RNR_RETRY_EXC_ERR";
    case WC_LOC_RDD_VIOL_ERR: return "WC_LOC_RDD_VIOL_ERR";
    case WC_REM_INV_REQ_ERR: return "WC_REM_INV_REQ_ERR";
    case WC_BAD_RESP_ERR: return "WC_BAD_RESP_ERR";
    case WC_LOC_ACCESS_ERR: return "WC_LOC_ACCESS_ERR";
    }
    return "WC_UNKNOWN";
}

inline const char* wc_opcode_name(WcOpcode opcode) {
    switch (opcode) {
    case WcOpcode::Send: return "SEND";
    case WcOpcode::Recv: return "RECV";
    case WcOpcode::RdmaWrite: return "RDMA_WRITE";
    case WcOpcode::RdmaWriteWithImm: return "RDMA_WRITE_WITH_IMM";
    case WcOpcode::RdmaRead: return "RDMA_READ";
    case WcOpcode::AtomicCas: return "ATOMIC_CAS";
    case WcOpcode::RecvRdmaWithImm: return "RECV_RDMA_WITH_IMM";
    case WcOpcode::Flush: return "FLUSH";
    }
    return "UNKNOWN";
}

inline const char* qp_state_name(QpState state) {
    switch (state) {
    case QpState::Reset: return "RESET";
    case QpState::Init: return "INIT";
    case QpState::Rtr: return "RTR";
    case QpState::Rts: return "RTS";
    case QpState::Sqe: return "SQE";
    case QpState::Err: return "ERR";
    }
    return "UNKNOWN";
}

struct Sge {
    uint64_t addr = 0;
    uint32_t length = 0;
    uint32_t lkey = kInvalidKey;
};

struct WorkRequest {
    uint64_t wr_id = 0;
    WcOpcode opcode = WcOpcode::RdmaWrite;
    uint32_t send_flags = 0;
    std::vector<Sge> sgl;
    uint64_t remote_addr = 0;
    uint32_t rkey = kInvalidKey;
    uint32_t immediate_data = 0;
    uint64_t atomic_compare = 0;
    uint64_t atomic_swap = 0;
};

struct RecvWorkRequest {
    uint64_t wr_id = 0;
    std::vector<Sge> sgl;
};

struct WorkCompletion {
    uint64_t wr_id = 0;
    WcStatus status = WC_SUCCESS;
    WcOpcode opcode = WcOpcode::Send;
    uint32_t qp_num = 0;
    uint32_t peer_qp_num = 0;
    uint64_t byte_len = 0;
    uint32_t immediate_data = 0;
    bool has_immediate = false;
    uint64_t atomic_old = 0;
};

struct PostResult {
    bool accepted = false;
    WcStatus status = WC_SUCCESS;
    uint64_t sequence = 0;
};

struct QpConfig {
    uint32_t qp_num = 1;
    PdId pd_id = kInvalidPdId;
    size_t sq_capacity = 16;
    size_t rq_capacity = 16;
    size_t cq_capacity = 64;
    uint32_t max_send_sge = 8;
    uint32_t max_recv_sge = 8;
    uint32_t max_rd_atomic = 1;
};

template <typename T>
class CircularQueue {
public:
    explicit CircularQueue(size_t capacity) : storage_(capacity), capacity_(capacity) {}

    bool push(const T& value) {
        if (full()) {
            return false;
        }
        storage_[tail_] = value;
        advance(tail_);
        ++count_;
        return true;
    }

    bool push(T&& value) {
        if (full()) {
            return false;
        }
        storage_[tail_] = std::move(value);
        advance(tail_);
        ++count_;
        return true;
    }

    bool pop(T& value) {
        if (empty()) {
            return false;
        }
        value = std::move(storage_[head_]);
        storage_[head_] = T{};
        advance(head_);
        --count_;
        return true;
    }

    T& front() {
        return storage_[head_];
    }

    const T& front() const {
        return storage_[head_];
    }

    T& at_offset(size_t offset) {
        return storage_[(head_ + offset) % capacity_];
    }

    const T& at_offset(size_t offset) const {
        return storage_[(head_ + offset) % capacity_];
    }

    size_t size() const noexcept {
        return count_;
    }

    size_t capacity() const noexcept {
        return capacity_;
    }

    bool empty() const noexcept {
        return count_ == 0;
    }

    bool full() const noexcept {
        return count_ == capacity_;
    }

    void clear() {
        for (T& item : storage_) {
            item = T{};
        }
        head_ = 0;
        tail_ = 0;
        count_ = 0;
    }

private:
    void advance(size_t& index) noexcept {
        index = (index + 1 == capacity_) ? 0 : index + 1;
    }

    std::vector<T> storage_;
    size_t capacity_;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
};

class CompletionQueue {
public:
    explicit CompletionQueue(size_t capacity = 64) : queue_(capacity) {}

    bool push(WorkCompletion completion) {
        return queue_.push(std::move(completion));
    }

    bool poll(WorkCompletion& completion) {
        return queue_.pop(completion);
    }

    size_t size() const noexcept {
        return queue_.size();
    }

    size_t capacity() const noexcept {
        return queue_.capacity();
    }

    bool empty() const noexcept {
        return queue_.empty();
    }

    void clear() {
        queue_.clear();
    }

private:
    CircularQueue<WorkCompletion> queue_;
};

class ProtectionDomain {
public:
    explicit ProtectionDomain(PdId id) : id_(id) {}

    PdId id() const noexcept {
        return id_;
    }

private:
    PdId id_;
};

class MemoryRegion {
public:
    MemoryRegion(const MemoryRegion&) = delete;
    MemoryRegion& operator=(const MemoryRegion&) = delete;

    MrId id() const noexcept {
        return id_;
    }

    PdId pd_id() const noexcept {
        return pd_id_;
    }

    uint64_t address() const noexcept {
        return address_;
    }

    size_t length() const noexcept {
        return length_;
    }

    uint32_t lkey() const noexcept {
        return lkey_;
    }

    uint32_t rkey() const noexcept {
        return rkey_;
    }

    uint64_t key_version() const noexcept {
        return key_version_;
    }

    AccessFlags access_flags() const noexcept {
        return access_flags_;
    }

    bool allows(AccessFlags flag) const noexcept {
        return (access_flags_ & flag) == flag;
    }

    bool contains(uint64_t address, uint64_t length) const noexcept {
        if (length > static_cast<uint64_t>(length_)) {
            return false;
        }
        if (address < address_) {
            return false;
        }
        return address - address_ <= static_cast<uint64_t>(length_) - length;
    }

    uint8_t* data() noexcept {
        return storage_.data();
    }

    const uint8_t* data() const noexcept {
        return storage_.data();
    }

    void copy_to(uint64_t address, void* destination, size_t count) const {
        if (!contains(address, static_cast<uint64_t>(count))) {
            throw std::out_of_range("memory region copy is out of bounds");
        }
        size_t offset = static_cast<size_t>(address - address_);
        std::memcpy(destination, storage_.data() + offset, count);
    }

    void copy_from(uint64_t address, const void* source, size_t count) {
        if (!contains(address, static_cast<uint64_t>(count))) {
            throw std::out_of_range("memory region copy is out of bounds");
        }
        size_t offset = static_cast<size_t>(address - address_);
        std::memcpy(storage_.data() + offset, source, count);
    }

private:
    friend class MemoryProtection;

    MemoryRegion(MrId id, PdId pd_id, uint64_t address, size_t length,
                 AccessFlags access_flags, uint32_t lkey, uint32_t rkey)
        : id_(id),
          pd_id_(pd_id),
          address_(address),
          length_(length),
          access_flags_(access_flags),
          lkey_(lkey),
          rkey_(rkey),
          key_version_(1),
          storage_(length, 0) {}

    void rotate_keys(uint32_t lkey, uint32_t rkey) noexcept {
        lkey_ = lkey;
        rkey_ = rkey;
        ++key_version_;
    }

    MrId id_;
    PdId pd_id_;
    uint64_t address_;
    size_t length_;
    AccessFlags access_flags_;
    uint32_t lkey_;
    uint32_t rkey_;
    uint64_t key_version_;
    std::vector<uint8_t> storage_;
};

struct KeyRotation {
    uint32_t lkey = kInvalidKey;
    uint32_t rkey = kInvalidKey;
    uint64_t version = 1;
};

class MemoryProtection {
public:
    PdId create_pd() {
        PdId id = next_pd_id_++;
        protection_domains_.emplace(id, std::make_unique<ProtectionDomain>(id));
        return id;
    }

    ProtectionDomain* pd(PdId id) {
        auto it = protection_domains_.find(id);
        return it == protection_domains_.end() ? nullptr : it->second.get();
    }

    bool has_pd(PdId id) const {
        return protection_domains_.find(id) != protection_domains_.end();
    }

    MemoryRegion& register_region(PdId pd_id, size_t length, AccessFlags access_flags) {
        if (!has_pd(pd_id)) {
            throw std::invalid_argument("unknown protection domain");
        }
        MrId mr_id = next_mr_id_++;
        uint64_t address = allocate_address(length);
        uint32_t lkey = allocate_key();
        uint32_t rkey = allocate_key();
        std::unique_ptr<MemoryRegion> region(
            new MemoryRegion(mr_id, pd_id, address, length, access_flags, lkey, rkey));
        MemoryRegion* raw = region.get();
        regions_.emplace(mr_id, std::move(region));
        lkey_index_.emplace(lkey, mr_id);
        rkey_index_.emplace(rkey, mr_id);
        return *raw;
    }

    bool invalidate_region(MrId mr_id) {
        auto it = regions_.find(mr_id);
        if (it == regions_.end()) {
            return false;
        }
        const MemoryRegion& region = *it->second;
        lkey_index_.erase(region.lkey());
        rkey_index_.erase(region.rkey());
        regions_.erase(it);
        return true;
    }

    KeyRotation rotate_keys(MrId mr_id) {
        MemoryRegion* region = region_by_id(mr_id);
        if (region == nullptr) {
            throw std::out_of_range("unknown memory region");
        }
        lkey_index_.erase(region->lkey());
        rkey_index_.erase(region->rkey());
        uint32_t lkey = allocate_key();
        uint32_t rkey = allocate_key();
        region->rotate_keys(lkey, rkey);
        lkey_index_.emplace(lkey, mr_id);
        rkey_index_.emplace(rkey, mr_id);
        return {lkey, rkey, region->key_version()};
    }

    MemoryRegion* region_by_id(MrId mr_id) {
        auto it = regions_.find(mr_id);
        return it == regions_.end() ? nullptr : it->second.get();
    }

    MemoryRegion* find_lkey(uint32_t lkey) {
        auto key_it = lkey_index_.find(lkey);
        if (key_it == lkey_index_.end()) {
            return nullptr;
        }
        return region_by_id(key_it->second);
    }

    MemoryRegion* find_rkey(uint32_t rkey) {
        auto key_it = rkey_index_.find(rkey);
        if (key_it == rkey_index_.end()) {
            return nullptr;
        }
        return region_by_id(key_it->second);
    }

    size_t pd_count() const noexcept {
        return protection_domains_.size();
    }

    size_t mr_count() const noexcept {
        return regions_.size();
    }

private:
    uint32_t allocate_key() noexcept {
        uint32_t key = next_key_++;
        if (next_key_ == kInvalidKey) {
            next_key_ = 1;
        }
        return key;
    }

    uint64_t allocate_address(size_t length) {
        uint64_t span = std::max<uint64_t>(4096U, static_cast<uint64_t>(length));
        uint64_t rounded = (span + 4095ULL) & ~4095ULL;
        if (rounded < span) {
            throw std::overflow_error("memory region address span overflow");
        }
        uint64_t address = next_address_;
        if (address > std::numeric_limits<uint64_t>::max() - rounded) {
            throw std::overflow_error("memory region address range overflow");
        }
        next_address_ = address + rounded;
        return address;
    }

    PdId next_pd_id_ = 1;
    MrId next_mr_id_ = 1;
    uint32_t next_key_ = 1;
    uint64_t next_address_ = 0x0000000100000000ULL;
    std::unordered_map<PdId, std::unique_ptr<ProtectionDomain>> protection_domains_;
    std::unordered_map<MrId, std::unique_ptr<MemoryRegion>> regions_;
    std::unordered_map<uint32_t, MrId> lkey_index_;
    std::unordered_map<uint32_t, MrId> rkey_index_;
};

struct ResolvedSge {
    MemoryRegion* region = nullptr;
    uint64_t address = 0;
    size_t offset = 0;
    uint32_t length = 0;
};

inline void copy_scatter_to_linear(const std::vector<ResolvedSge>& source,
                                   MemoryRegion& destination,
                                   uint64_t destination_address,
                                   uint64_t total_length) {
    size_t destination_offset = static_cast<size_t>(destination_address - destination.address());
    size_t copied = 0;
    for (const ResolvedSge& segment : source) {
        std::memcpy(destination.data() + destination_offset + copied,
                    segment.region->data() + segment.offset,
                    static_cast<size_t>(segment.length));
        copied += static_cast<size_t>(segment.length);
    }
    if (static_cast<uint64_t>(copied) != total_length) {
        throw std::runtime_error("scatter-gather length mismatch");
    }
}

inline void copy_linear_to_scatter(MemoryRegion& source,
                                   uint64_t source_address,
                                   const std::vector<ResolvedSge>& destination,
                                   uint64_t total_length) {
    size_t source_offset = static_cast<size_t>(source_address - source.address());
    size_t copied = 0;
    for (const ResolvedSge& segment : destination) {
        std::memcpy(segment.region->data() + segment.offset,
                    source.data() + source_offset + copied,
                    static_cast<size_t>(segment.length));
        copied += static_cast<size_t>(segment.length);
    }
    if (static_cast<uint64_t>(copied) != total_length) {
        throw std::runtime_error("scatter-gather length mismatch");
    }
}

inline void copy_scatter_to_scatter(const std::vector<ResolvedSge>& source,
                                    const std::vector<ResolvedSge>& destination,
                                    uint64_t total_length) {
    size_t source_index = 0;
    size_t source_offset = 0;
    size_t destination_index = 0;
    size_t destination_offset = 0;
    size_t remaining = static_cast<size_t>(total_length);

    while (remaining > 0) {
        if (source_index >= source.size() || destination_index >= destination.size()) {
            throw std::runtime_error("scatter-gather cursor exhausted");
        }
        const ResolvedSge& source_segment = source[source_index];
        const ResolvedSge& destination_segment = destination[destination_index];
        size_t source_available = static_cast<size_t>(source_segment.length) - source_offset;
        size_t destination_available = static_cast<size_t>(destination_segment.length) - destination_offset;
        size_t chunk = std::min(remaining, std::min(source_available, destination_available));

        std::memcpy(destination_segment.region->data() + destination_segment.offset + destination_offset,
                    source_segment.region->data() + source_segment.offset + source_offset,
                    chunk);
        source_offset += chunk;
        destination_offset += chunk;
        remaining -= chunk;

        if (source_offset == static_cast<size_t>(source_segment.length)) {
            ++source_index;
            source_offset = 0;
        }
        if (destination_offset == static_cast<size_t>(destination_segment.length)) {
            ++destination_index;
            destination_offset = 0;
        }
    }
}

class QueuePair {
public:
    QueuePair(MemoryProtection& memory, QpConfig config)
        : memory_(memory),
          config_(std::move(config)),
          sq_(config_.sq_capacity),
          rq_(config_.rq_capacity),
          cq_(config_.cq_capacity) {
        if (config_.sq_capacity == 0 || config_.rq_capacity == 0 || config_.cq_capacity == 0) {
            throw std::invalid_argument("queue capacities must be positive");
        }
        if (config_.max_send_sge == 0 || config_.max_recv_sge == 0) {
            throw std::invalid_argument("maximum SGE counts must be positive");
        }
        if (config_.max_rd_atomic == 0) {
            throw std::invalid_argument("max_rd_atomic must be positive");
        }
    }

    uint32_t qp_num() const noexcept {
        return config_.qp_num;
    }

    PdId pd_id() const noexcept {
        return config_.pd_id;
    }

    QpState state() const noexcept {
        return state_;
    }

    CompletionQueue& cq() noexcept {
        return cq_;
    }

    size_t sq_capacity() const noexcept {
        return config_.sq_capacity;
    }

    size_t rq_capacity() const noexcept {
        return config_.rq_capacity;
    }

    size_t sq_used() const noexcept {
        return sq_.size();
    }

    size_t rq_used() const noexcept {
        return rq_.size();
    }

    size_t cq_pending() const noexcept {
        return cq_.size();
    }

    uint32_t outstanding_rd_atomic() const noexcept {
        return outstanding_rd_atomic_;
    }

    bool cq_overflow() const noexcept {
        return cq_overflow_;
    }

    QueuePair* peer() const noexcept {
        return peer_;
    }

    void set_peer(QueuePair& peer) noexcept {
        peer_ = &peer;
    }

    bool transition_init() noexcept {
        if (state_ != QpState::Reset && state_ != QpState::Init) {
            return false;
        }
        state_ = QpState::Init;
        return true;
    }

    bool transition_rtr(QueuePair& peer) noexcept {
        if (state_ != QpState::Init && state_ != QpState::Rtr) {
            return false;
        }
        peer_ = &peer;
        state_ = QpState::Rtr;
        return true;
    }

    bool transition_rts() noexcept {
        if (state_ != QpState::Rtr && state_ != QpState::Rts) {
            return false;
        }
        state_ = QpState::Rts;
        return true;
    }

    void enter_sqe() noexcept {
        if (state_ == QpState::Rtr || state_ == QpState::Rts || state_ == QpState::Sqe) {
            state_ = QpState::Sqe;
        }
    }

    void enter_error() noexcept {
        state_ = QpState::Err;
    }

    void reset() noexcept {
        state_ = QpState::Reset;
        peer_ = nullptr;
        cq_overflow_ = false;
        outstanding_rd_atomic_ = 0;
        pending_reads_.clear();
        sq_.clear();
        rq_.clear();
        cq_.clear();
    }

    PostResult enqueue_send(const WorkRequest& request) {
        if (state_ != QpState::Rts) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        if (sq_.full()) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        SendSlot slot;
        slot.wr = request;
        slot.sequence = next_sequence_++;
        uint64_t sequence = slot.sequence;
        if (!sq_.push(std::move(slot))) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        return PostResult{true, WC_SUCCESS, sequence};
    }

    PostResult enqueue_send(WorkRequest&& request) {
        if (state_ != QpState::Rts) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        if (sq_.full()) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        SendSlot slot;
        slot.wr = std::move(request);
        slot.sequence = next_sequence_++;
        uint64_t sequence = slot.sequence;
        if (!sq_.push(std::move(slot))) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        return PostResult{true, WC_SUCCESS, sequence};
    }

    PostResult post_send(const WorkRequest& request) {
        PostResult result = enqueue_send(request);
        if (!result.accepted) {
            return result;
        }
        pump_sq();
        complete_pending_reads();
        return result;
    }

    PostResult post_send(WorkRequest&& request) {
        PostResult result = enqueue_send(std::move(request));
        if (!result.accepted) {
            return result;
        }
        pump_sq();
        complete_pending_reads();
        return result;
    }

    PostResult post_recv(const RecvWorkRequest& request) {
        if (state_ != QpState::Rtr && state_ != QpState::Rts) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        if (rq_.full()) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        if (request.sgl.size() > static_cast<size_t>(config_.max_recv_sge)) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        RecvSlot slot;
        slot.wr = request;
        if (!rq_.push(std::move(slot))) {
            return PostResult{false, WC_LOC_QP_OP_ERR, 0};
        }
        return PostResult{true, WC_SUCCESS, 0};
    }

    bool poll_cq(WorkCompletion& completion) {
        return cq_.poll(completion);
    }

    size_t drain_cq(std::vector<WorkCompletion>& completions) {
        WorkCompletion completion;
        while (poll_cq(completion)) {
            completions.push_back(std::move(completion));
        }
        return completions.size();
    }

    void pump_sq() {
        while (state_ == QpState::Rts) {
            size_t offset = first_unprocessed_offset();
            if (offset == npos) {
                break;
            }
            SendSlot& slot = sq_.at_offset(offset);
            execute_slot(slot, offset);
        }
    }

    void complete_pending_reads() {
        if (state_ != QpState::Rts) {
            return;
        }
        for (const PendingRead& pending : pending_reads_) {
            if (outstanding_rd_atomic_ > 0) {
                --outstanding_rd_atomic_;
            }
            if (SendSlot* slot = find_slot(pending.sequence)) {
                slot->read_pending = false;
            }
            WorkCompletion completion = make_completion(
                pending.wr_id, WC_SUCCESS, WcOpcode::RdmaRead, pending.byte_length);
            if (pending.signaled) {
                if (!emit_completion(std::move(completion))) {
                    size_t offset = find_offset(pending.sequence);
                    enter_error_cascade(offset == npos ? 0 : offset);
                    return;
                }
                reclaim_through(pending.sequence);
            }
        }
        pending_reads_.clear();
    }

    WcStatus deliver_send(const std::vector<ResolvedSge>& source,
                           uint64_t total_length,
                           uint32_t origin_qp_num) {
        if (state_ != QpState::Rtr && state_ != QpState::Rts) {
            return WC_REM_OP_ERR;
        }
        if (rq_.empty()) {
            return WC_RNR_RETRY_EXC_ERR;
        }
        const RecvSlot& recv_slot = rq_.front();
        uint64_t destination_total = 0;
        std::vector<ResolvedSge> destination;
        WcStatus status = validate_sgl(
            recv_slot.wr.sgl, config_.pd_id, true, config_.max_recv_sge,
            destination_total, destination);
        if (status != WC_SUCCESS) {
            return status;
        }
        if (destination_total < total_length) {
            return WC_LOC_LEN_ERR;
        }
        try {
            copy_scatter_to_scatter(source, destination, total_length);
        } catch (const std::exception&) {
            return WC_LOC_LEN_ERR;
        }
        uint64_t recv_wr_id = recv_slot.wr.wr_id;
        RecvSlot removed;
        rq_.pop(removed);
        WorkCompletion completion = make_completion(
            recv_wr_id, WC_SUCCESS, WcOpcode::Recv, total_length);
        completion.peer_qp_num = origin_qp_num;
        emit_completion(std::move(completion));
        return WC_SUCCESS;
    }

    WcStatus deliver_write_with_immediate(uint32_t immediate_data, uint32_t origin_qp_num) {
        if (state_ != QpState::Rtr && state_ != QpState::Rts) {
            return WC_REM_OP_ERR;
        }
        if (rq_.empty()) {
            return WC_RNR_RETRY_EXC_ERR;
        }
        const RecvSlot& recv_slot = rq_.front();
        uint64_t destination_total = 0;
        std::vector<ResolvedSge> destination;
        WcStatus status = validate_sgl(
            recv_slot.wr.sgl, config_.pd_id, true, config_.max_recv_sge,
            destination_total, destination);
        if (status != WC_SUCCESS) {
            return status;
        }
        uint64_t recv_wr_id = recv_slot.wr.wr_id;
        RecvSlot removed;
        rq_.pop(removed);
        WorkCompletion completion = make_completion(
            recv_wr_id, WC_SUCCESS, WcOpcode::RecvRdmaWithImm, 0);
        completion.peer_qp_num = origin_qp_num;
        completion.has_immediate = true;
        completion.immediate_data = immediate_data;
        emit_completion(std::move(completion));
        return WC_SUCCESS;
    }

private:
    static constexpr size_t npos = static_cast<size_t>(-1);

    struct SendSlot {
        WorkRequest wr;
        uint64_t sequence = 0;
        bool processed = false;
        bool read_pending = false;
    };

    struct RecvSlot {
        RecvWorkRequest wr;
    };

    struct PendingRead {
        uint64_t sequence = 0;
        uint64_t wr_id = 0;
        bool signaled = false;
        uint64_t byte_length = 0;
    };

    MemoryProtection& memory_;
    QpConfig config_;
    QpState state_ = QpState::Reset;
    QueuePair* peer_ = nullptr;
    CircularQueue<SendSlot> sq_;
    CircularQueue<RecvSlot> rq_;
    CompletionQueue cq_;
    uint64_t next_sequence_ = 1;
    uint32_t outstanding_rd_atomic_ = 0;
    bool cq_overflow_ = false;
    std::vector<PendingRead> pending_reads_;

    WorkCompletion make_completion(uint64_t wr_id, WcStatus status,
                                    WcOpcode opcode, uint64_t byte_length) const {
        WorkCompletion completion;
        completion.wr_id = wr_id;
        completion.status = status;
        completion.opcode = opcode;
        completion.qp_num = config_.qp_num;
        completion.byte_len = byte_length;
        return completion;
    }

    bool emit_completion(WorkCompletion completion) {
        if (cq_.push(std::move(completion))) {
            return true;
        }
        cq_overflow_ = true;
        state_ = QpState::Err;
        return false;
    }

    WcStatus validate_sgl(const std::vector<Sge>& sgl, PdId pd_id,
                          bool require_local_write, uint32_t max_sge,
                          uint64_t& total_length,
                          std::vector<ResolvedSge>& resolved) {
        total_length = 0;
        resolved.clear();
        if (sgl.size() > static_cast<size_t>(max_sge)) {
            return WC_LOC_QP_OP_ERR;
        }
        for (const Sge& segment : sgl) {
            MemoryRegion* region = memory_.find_lkey(segment.lkey);
            if (region == nullptr) {
                return WC_LOC_PROT_ERR;
            }
            if (region->pd_id() != pd_id) {
                return WC_LOC_PROT_ERR;
            }
            if (require_local_write && !region->allows(IBV_ACCESS_LOCAL_WRITE)) {
                return WC_LOC_PROT_ERR;
            }
            if (!region->contains(segment.addr, static_cast<uint64_t>(segment.length))) {
                return WC_LOC_LEN_ERR;
            }
            uint64_t next_total = total_length + static_cast<uint64_t>(segment.length);
            if (next_total < total_length) {
                return WC_LOC_LEN_ERR;
            }
            total_length = next_total;
            resolved.push_back(ResolvedSge{
                region,
                segment.addr,
                static_cast<size_t>(segment.addr - region->address()),
                segment.length
            });
        }
        return WC_SUCCESS;
    }

    WcStatus validate_remote_key(uint32_t rkey, uint64_t address, uint64_t length,
                                  AccessFlags required_access,
                                  MemoryRegion*& region) {
        region = memory_.find_rkey(rkey);
        if (region == nullptr) {
            return WC_REM_ACCESS_ERR;
        }
        if (!region->allows(required_access)) {
            return WC_REM_ACCESS_ERR;
        }
        if (!region->contains(address, length)) {
            return WC_REM_ACCESS_ERR;
        }
        return WC_SUCCESS;
    }

    size_t first_unprocessed_offset() const {
        for (size_t offset = 0; offset < sq_.size(); ++offset) {
            if (!sq_.at_offset(offset).processed) {
                return offset;
            }
        }
        return npos;
    }

    size_t find_offset(uint64_t sequence) const {
        for (size_t offset = 0; offset < sq_.size(); ++offset) {
            if (sq_.at_offset(offset).sequence == sequence) {
                return offset;
            }
        }
        return npos;
    }

    SendSlot* find_slot(uint64_t sequence) {
        size_t offset = find_offset(sequence);
        if (offset == npos) {
            return nullptr;
        }
        return &sq_.at_offset(offset);
    }

    void reclaim_through(uint64_t sequence) {
        while (!sq_.empty() && sq_.front().sequence <= sequence) {
            SendSlot removed;
            sq_.pop(removed);
        }
    }

    void finish_success(SendSlot& slot, size_t offset, WcOpcode completion_opcode,
                        uint64_t byte_length, uint64_t atomic_old = 0) {
        slot.processed = true;
        if ((slot.wr.send_flags & IBV_SEND_SIGNALED) == 0) {
            return;
        }
        WorkCompletion completion = make_completion(
            slot.wr.wr_id, WC_SUCCESS, completion_opcode, byte_length);
        completion.atomic_old = atomic_old;
        if (!emit_completion(std::move(completion))) {
            enter_error_cascade(offset);
            return;
        }
        reclaim_through(slot.sequence);
    }

    void fail_slot(SendSlot& slot, size_t offset, WcStatus status,
                   WcOpcode completion_opcode, uint64_t byte_length) {
        WorkCompletion completion = make_completion(
            slot.wr.wr_id, status, completion_opcode, byte_length);
        emit_completion(std::move(completion));
        enter_error_cascade(offset);
    }

    void enter_error_cascade(size_t failed_offset) {
        state_ = QpState::Err;

        for (const PendingRead& pending : pending_reads_) {
            WorkCompletion flush = make_completion(
                pending.wr_id, WC_WR_FLUSH_ERR, WcOpcode::RdmaRead, pending.byte_length);
            emit_completion(std::move(flush));
        }
        pending_reads_.clear();
        outstanding_rd_atomic_ = 0;

        for (size_t offset = 0; offset < sq_.size(); ++offset) {
            if (offset == failed_offset) {
                continue;
            }
            const SendSlot& candidate = sq_.at_offset(offset);
            if (candidate.read_pending || candidate.processed) {
                continue;
            }
            WorkCompletion flush = make_completion(
                candidate.wr.wr_id, WC_WR_FLUSH_ERR, candidate.wr.opcode, 0);
            emit_completion(std::move(flush));
        }
        sq_.clear();

        RecvSlot flushed_recv;
        while (rq_.pop(flushed_recv)) {
            WorkCompletion flush = make_completion(
                flushed_recv.wr.wr_id, WC_WR_FLUSH_ERR, WcOpcode::Recv, 0);
            emit_completion(std::move(flush));
        }
    }

    uint64_t perform_atomic_cas(MemoryRegion& region, uint64_t address,
                                uint64_t compare, uint64_t swap) {
        size_t offset = static_cast<size_t>(address - region.address());
        uint8_t* target = region.data() + offset;
        uint64_t current = 0;
        std::memcpy(&current, target, sizeof(current));
        uint64_t old_value = current;
        if (current == compare) {
            std::memcpy(target, &swap, sizeof(swap));
        }
        return old_value;
    }

    void execute_slot(SendSlot& slot, size_t offset) {
        const WorkRequest& request = slot.wr;
        WcOpcode opcode = request.opcode;
        uint64_t total_length = 0;
        std::vector<ResolvedSge> local_sgl;

        if (opcode == WcOpcode::Send ||
            opcode == WcOpcode::RdmaWrite ||
            opcode == WcOpcode::RdmaWriteWithImm ||
            opcode == WcOpcode::RdmaRead) {
            bool require_local_write = opcode == WcOpcode::RdmaRead;
            WcStatus status = validate_sgl(
                request.sgl, config_.pd_id, require_local_write,
                config_.max_send_sge, total_length, local_sgl);
            if (status != WC_SUCCESS) {
                fail_slot(slot, offset, status, opcode, total_length);
                return;
            }
        } else if (opcode == WcOpcode::AtomicCas) {
            if (!request.sgl.empty()) {
                fail_slot(slot, offset, WC_LOC_LEN_ERR, opcode, 8);
                return;
            }
            total_length = 8;
        } else {
            fail_slot(slot, offset, WC_LOC_QP_OP_ERR, opcode, 0);
            return;
        }

        if (opcode == WcOpcode::Send) {
            if (peer_ == nullptr) {
                fail_slot(slot, offset, WC_LOC_QP_OP_ERR, opcode, total_length);
                return;
            }
            WcStatus delivery = peer_->deliver_send(local_sgl, total_length, config_.qp_num);
            if (delivery != WC_SUCCESS) {
                fail_slot(slot, offset, delivery, opcode, total_length);
                return;
            }
            finish_success(slot, offset, WcOpcode::Send, total_length);
            return;
        }

        if (opcode == WcOpcode::RdmaWrite || opcode == WcOpcode::RdmaWriteWithImm) {
            MemoryRegion* remote_region = nullptr;
            WcStatus status = validate_remote_key(
                request.rkey, request.remote_addr, total_length,
                IBV_ACCESS_REMOTE_WRITE, remote_region);
            if (status != WC_SUCCESS) {
                fail_slot(slot, offset, status, WcOpcode::RdmaWrite, total_length);
                return;
            }
            try {
                copy_scatter_to_linear(local_sgl, *remote_region,
                                       request.remote_addr, total_length);
            } catch (const std::exception&) {
                fail_slot(slot, offset, WC_LOC_LEN_ERR, WcOpcode::RdmaWrite, total_length);
                return;
            }

            if (opcode == WcOpcode::RdmaWriteWithImm) {
                if (peer_ == nullptr) {
                    fail_slot(slot, offset, WC_LOC_QP_OP_ERR, WcOpcode::RdmaWrite, total_length);
                    return;
                }
                WcStatus delivery = peer_->deliver_write_with_immediate(
                    request.immediate_data, config_.qp_num);
                if (delivery != WC_SUCCESS) {
                    fail_slot(slot, offset, delivery, WcOpcode::RdmaWrite, total_length);
                    return;
                }
            }
            finish_success(slot, offset, WcOpcode::RdmaWrite, total_length);
            return;
        }

        if (opcode == WcOpcode::RdmaRead) {
            MemoryRegion* remote_region = nullptr;
            WcStatus status = validate_remote_key(
                request.rkey, request.remote_addr, total_length,
                IBV_ACCESS_REMOTE_READ, remote_region);
            if (status != WC_SUCCESS) {
                fail_slot(slot, offset, status, opcode, total_length);
                return;
            }
            if (outstanding_rd_atomic_ >= config_.max_rd_atomic) {
                fail_slot(slot, offset, WC_LOC_RDD_VIOL_ERR, opcode, total_length);
                return;
            }
            try {
                copy_linear_to_scatter(*remote_region, request.remote_addr,
                                       local_sgl, total_length);
            } catch (const std::exception&) {
                fail_slot(slot, offset, WC_LOC_LEN_ERR, opcode, total_length);
                return;
            }
            slot.processed = true;
            slot.read_pending = true;
            ++outstanding_rd_atomic_;
            pending_reads_.push_back(PendingRead{
                slot.sequence, request.wr_id,
                (request.send_flags & IBV_SEND_SIGNALED) != 0,
                total_length
            });
            return;
        }

        if (opcode == WcOpcode::AtomicCas) {
            MemoryRegion* remote_region = nullptr;
            WcStatus status = validate_remote_key(
                request.rkey, request.remote_addr, 8,
                IBV_ACCESS_REMOTE_ATOMIC, remote_region);
            if (status != WC_SUCCESS) {
                fail_slot(slot, offset, status, opcode, 8);
                return;
            }
            if (request.remote_addr % 8U != 0) {
                fail_slot(slot, offset, WC_REM_INV_REQ_ERR, opcode, 8);
                return;
            }
            if (outstanding_rd_atomic_ >= config_.max_rd_atomic) {
                fail_slot(slot, offset, WC_LOC_RDD_VIOL_ERR, opcode, 8);
                return;
            }
            ++outstanding_rd_atomic_;
            uint64_t old_value = 0;
            try {
                old_value = perform_atomic_cas(
                    *remote_region, request.remote_addr,
                    request.atomic_compare, request.atomic_swap);
            } catch (const std::exception&) {
                --outstanding_rd_atomic_;
                fail_slot(slot, offset, WC_REM_ACCESS_ERR, opcode, 8);
                return;
            }
            if (outstanding_rd_atomic_ > 0) {
                --outstanding_rd_atomic_;
            }
            finish_success(slot, offset, opcode, 8, old_value);
            return;
        }

        fail_slot(slot, offset, WC_LOC_QP_OP_ERR, opcode, 0);
    }
};

inline void connect_qps(QueuePair& local, QueuePair& remote) {
    local.set_peer(remote);
    remote.set_peer(local);
    local.transition_rtr(remote);
    remote.transition_rtr(local);
    local.transition_rts();
    remote.transition_rts();
}

class RdmaFabric {
public:
    PdId create_pd() {
        return memory_.create_pd();
    }

    MemoryProtection& memory() noexcept {
        return memory_;
    }

    const MemoryProtection& memory() const noexcept {
        return memory_;
    }

    MemoryRegion& register_region(PdId pd_id, size_t length, AccessFlags access_flags) {
        return memory_.register_region(pd_id, length, access_flags);
    }

    bool invalidate_region(MrId mr_id) {
        return memory_.invalidate_region(mr_id);
    }

    KeyRotation rotate_keys(MrId mr_id) {
        return memory_.rotate_keys(mr_id);
    }

    QueuePair& create_qp(const QpConfig& config) {
        if (qps_.find(config.qp_num) != qps_.end()) {
            throw std::invalid_argument("duplicate QP number");
        }
        auto qp = std::make_unique<QueuePair>(memory_, config);
        QueuePair* raw = qp.get();
        qps_.emplace(config.qp_num, std::move(qp));
        return *raw;
    }

    QueuePair* qp(uint32_t qp_num) {
        auto it = qps_.find(qp_num);
        return it == qps_.end() ? nullptr : it->second.get();
    }

    void connect(uint32_t local_qp_num, uint32_t remote_qp_num) {
        QueuePair* local = qp(local_qp_num);
        QueuePair* remote = qp(remote_qp_num);
        if (local == nullptr || remote == nullptr) {
            throw std::invalid_argument("unknown QP number");
        }
        connect_qps(*local, *remote);
    }

private:
    MemoryProtection memory_;
    std::unordered_map<uint32_t, std::unique_ptr<QueuePair>> qps_;
};

inline constexpr const char* rdma_core_version() noexcept {
    return "1.0.0";
}

} // namespace rdma_sim
