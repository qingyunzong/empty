#ifndef MGA_TIP_HPP
#define MGA_TIP_HPP

#include "mga/visibility.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace mga {

inline constexpr unsigned kTransactionStatusBits = 2;

enum class TransactionStatus : std::uint8_t {
    Active = 0,
    Limbo = 1,
    Dead = 2,
    Committed = 3
};

[[nodiscard]] const char* transactionStatusName(TransactionStatus status) noexcept;

struct Watermarks {
    TransactionId oldestActive = 1;
    TransactionId oldestInteresting = 1;
    TransactionId oldestSnapshot = 1;
    TransactionId nextTransaction = 1;
};

struct TransactionEntry {
    TransactionId id = kNoTransaction;
    TransactionStatus status = TransactionStatus::Active;
};

class TIPPage {
public:
    explicit TIPPage(std::size_t transactionCapacity);

    [[nodiscard]] std::size_t transactionCapacity() const noexcept;
    [[nodiscard]] std::size_t bitmapBytes() const noexcept;
    [[nodiscard]] TransactionStatus status(std::size_t slot) const;
    void setStatus(std::size_t slot, TransactionStatus status);
    [[nodiscard]] const std::vector<std::uint8_t>& bitmap() const noexcept;

    [[nodiscard]] static std::size_t packedByteCount(std::size_t transactionCapacity) noexcept;
    [[nodiscard]] static std::size_t bitOffsetForSlot(std::size_t slot) noexcept;

private:
    std::size_t capacity_;
    std::vector<std::uint8_t> bitmap_;
};

class TIPManager;

class Snapshot final : public VisibilityView {
public:
    ~Snapshot() override;

    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;
    Snapshot(Snapshot&&) = delete;
    Snapshot& operator=(Snapshot&&) = delete;

    [[nodiscard]] bool canSee(TransactionId creator) const override;
    [[nodiscard]] TransactionId ownerTransaction() const noexcept;
    [[nodiscard]] TransactionId horizon() const noexcept;
    [[nodiscard]] bool wasInFlightAtCreation(TransactionId transaction) const noexcept;
    [[nodiscard]] std::size_t inFlightCount() const noexcept;

private:
    friend class TIPManager;

    Snapshot(TIPManager* manager,
             std::uint64_t pinId,
             TransactionId owner,
             TransactionId horizon,
             std::vector<TransactionId> inFlight);

    TIPManager* manager_;
    std::uint64_t pinId_;
    TransactionId owner_;
    TransactionId horizon_;
    std::vector<TransactionId> inFlight_;
};

class ReadCommittedView final : public VisibilityView {
public:
    explicit ReadCommittedView(const TIPManager& manager,
                               TransactionId ownTransaction = kNoTransaction);

    [[nodiscard]] bool canSee(TransactionId creator) const override;

private:
    const TIPManager* manager_;
    TransactionId own_;
};

class TIPManager {
public:
    explicit TIPManager(std::size_t transactionsPerPage = 16384);

    TIPManager(const TIPManager&) = delete;
    TIPManager& operator=(const TIPManager&) = delete;
    TIPManager(TIPManager&&) = delete;
    TIPManager& operator=(TIPManager&&) = delete;

    TransactionId beginTransaction();

    void prepareTransaction(TransactionId transaction);
    void commitTransaction(TransactionId transaction);
    void markTransactionDead(TransactionId transaction);

    [[nodiscard]] TransactionStatus status(TransactionId transaction) const;
    [[nodiscard]] std::optional<TransactionStatus> tryStatus(TransactionId transaction) const;
    [[nodiscard]] bool isAllocated(TransactionId transaction) const;
    [[nodiscard]] TransactionId nextTransactionId() const;

    [[nodiscard]] std::vector<TransactionEntry> transactions() const;
    [[nodiscard]] std::vector<TransactionId> deadTransactions() const;

    void markDeadCleaned(TransactionId transaction);
    [[nodiscard]] bool isDeadCleaned(TransactionId transaction) const;

    [[nodiscard]] std::shared_ptr<Snapshot> acquireSnapshot(TransactionId owner);

    [[nodiscard]] Watermarks watermarks() const;
    void refreshWatermarks();

    [[nodiscard]] std::size_t transactionsPerPage() const noexcept;
    [[nodiscard]] std::size_t pageCount() const;
    [[nodiscard]] std::vector<std::uint8_t> tipPageBitmap(std::size_t pageIndex) const;

private:
    struct SnapshotPin {
        TransactionId owner = kNoTransaction;
    };

    void releaseSnapshot(std::uint64_t pinId) noexcept;
    void refreshWatermarksLocked();
    void ensurePageForSlot(std::size_t slotIndex);
    [[nodiscard]] TransactionStatus statusLocked(TransactionId transaction) const;
    [[nodiscard]] std::size_t slotIndexFor(TransactionId transaction) const;
    [[nodiscard]] std::pair<std::size_t, std::size_t>
    pageAndSlotFor(TransactionId transaction) const;

    mutable std::mutex mutex_;
    std::size_t transactionsPerPage_;
    std::vector<std::unique_ptr<TIPPage>> pages_;
    TransactionId nextTransaction_ = 1;
    std::uint64_t nextSnapshotPin_ = 1;
    std::map<std::uint64_t, SnapshotPin> snapshotPins_;
    std::multiset<TransactionId> snapshotOwners_;
    std::set<TransactionId> activeTransactions_;
    std::set<TransactionId> interestingTransactions_;
    std::unordered_set<TransactionId> cleanedDeadTransactions_;
    Watermarks watermarks_;

    friend class Snapshot;
};

}

#endif
