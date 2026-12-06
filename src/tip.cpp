#include "mga/tip.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mga {

const char* transactionStatusName(TransactionStatus status) noexcept {
    switch (status) {
    case TransactionStatus::Active:
        return "Active";
    case TransactionStatus::Limbo:
        return "Limbo";
    case TransactionStatus::Dead:
        return "Dead";
    case TransactionStatus::Committed:
        return "Committed";
    }
    return "Unknown";
}

std::size_t TIPPage::packedByteCount(std::size_t transactionCapacity) noexcept {
    const std::size_t completeBytes = transactionCapacity / 4;
    const std::size_t extra = (transactionCapacity % 4 == 0) ? 0 : 1;
    if (completeBytes > std::numeric_limits<std::size_t>::max() - extra) {
        return std::numeric_limits<std::size_t>::max();
    }
    return completeBytes + extra;
}

std::size_t TIPPage::bitOffsetForSlot(std::size_t slot) noexcept {
    if (slot > std::numeric_limits<std::size_t>::max() / kTransactionStatusBits) {
        return std::numeric_limits<std::size_t>::max();
    }
    return slot * kTransactionStatusBits;
}

TIPPage::TIPPage(std::size_t transactionCapacity)
    : capacity_(transactionCapacity), bitmap_(packedByteCount(transactionCapacity), 0U) {
    if (transactionCapacity == 0) {
        throw std::invalid_argument("TIP page capacity must be nonzero");
    }
}

std::size_t TIPPage::transactionCapacity() const noexcept {
    return capacity_;
}

std::size_t TIPPage::bitmapBytes() const noexcept {
    return bitmap_.size();
}

TransactionStatus TIPPage::status(std::size_t slot) const {
    if (slot >= capacity_) {
        throw std::out_of_range("TIP slot is outside page capacity");
    }
    const std::size_t bitOffset = bitOffsetForSlot(slot);
    const std::size_t byteIndex = bitOffset / 8U;
    const unsigned shift = static_cast<unsigned>(bitOffset % 8U);
    const std::uint8_t packed = bitmap_.at(byteIndex);
    const std::uint8_t value =
        static_cast<std::uint8_t>((packed >> shift) & static_cast<std::uint8_t>(0x03U));
    return static_cast<TransactionStatus>(value);
}

void TIPPage::setStatus(std::size_t slot, TransactionStatus status) {
    if (slot >= capacity_) {
        throw std::out_of_range("TIP slot is outside page capacity");
    }
    const std::size_t bitOffset = bitOffsetForSlot(slot);
    const std::size_t byteIndex = bitOffset / 8U;
    const unsigned shift = static_cast<unsigned>(bitOffset % 8U);
    const std::uint8_t value = static_cast<std::uint8_t>(status);
    const std::uint8_t mask = static_cast<std::uint8_t>(0x03U << shift);
    const std::uint8_t shiftedValue = static_cast<std::uint8_t>(value << shift);
    bitmap_[byteIndex] = static_cast<std::uint8_t>(
        (bitmap_[byteIndex] & static_cast<std::uint8_t>(~mask)) | (shiftedValue & mask));
}

const std::vector<std::uint8_t>& TIPPage::bitmap() const noexcept {
    return bitmap_;
}

Snapshot::Snapshot(TIPManager* manager,
                   std::uint64_t pinId,
                   TransactionId owner,
                   TransactionId horizon,
                   std::vector<TransactionId> inFlight)
    : manager_(manager), pinId_(pinId), owner_(owner), horizon_(horizon),
      inFlight_(std::move(inFlight)) {
    std::sort(inFlight_.begin(), inFlight_.end());
}

Snapshot::~Snapshot() {
    if (manager_ != nullptr) {
        manager_->releaseSnapshot(pinId_);
    }
}

bool Snapshot::canSee(TransactionId creator) const {
    if (creator == kNoTransaction) {
        return false;
    }
    if (creator == owner_) {
        return true;
    }
    if (creator >= horizon_) {
        return false;
    }
    return !std::binary_search(inFlight_.begin(), inFlight_.end(), creator);
}

TransactionId Snapshot::ownerTransaction() const noexcept {
    return owner_;
}

TransactionId Snapshot::horizon() const noexcept {
    return horizon_;
}

bool Snapshot::wasInFlightAtCreation(TransactionId transaction) const noexcept {
    return std::binary_search(inFlight_.begin(), inFlight_.end(), transaction);
}

std::size_t Snapshot::inFlightCount() const noexcept {
    return inFlight_.size();
}

ReadCommittedView::ReadCommittedView(const TIPManager& manager, TransactionId ownTransaction)
    : manager_(&manager), own_(ownTransaction) {
}

bool ReadCommittedView::canSee(TransactionId creator) const {
    if (creator == kNoTransaction) {
        return false;
    }
    if (creator == own_) {
        return true;
    }
    return manager_->tryStatus(creator).value_or(TransactionStatus::Active) ==
           TransactionStatus::Committed;
}

TIPManager::TIPManager(std::size_t transactionsPerPage)
    : transactionsPerPage_(transactionsPerPage) {
    if (transactionsPerPage == 0) {
        throw std::invalid_argument("transactions per TIP page must be nonzero");
    }
    watermarks_.oldestActive = 1;
    watermarks_.oldestInteresting = 1;
    watermarks_.oldestSnapshot = 1;
    watermarks_.nextTransaction = 1;
}

TransactionId TIPManager::beginTransaction() {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t slotIndex = slotIndexFor(nextTransaction_);
    ensurePageForSlot(slotIndex);
    const std::size_t pageIndex = slotIndex / transactionsPerPage_;
    const std::size_t pageSlot = slotIndex % transactionsPerPage_;
    pages_.at(pageIndex)->setStatus(pageSlot, TransactionStatus::Active);
    const TransactionId assigned = nextTransaction_;
    ++nextTransaction_;
    activeTransactions_.insert(assigned);
    interestingTransactions_.insert(assigned);
    refreshWatermarksLocked();
    return assigned;
}

void TIPManager::prepareTransaction(TransactionId transaction) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TransactionStatus current = statusLocked(transaction);
    if (current != TransactionStatus::Active) {
        throw std::logic_error("only an Active transaction can enter Limbo");
    }
    const auto location = pageAndSlotFor(transaction);
    pages_.at(location.first)->setStatus(location.second, TransactionStatus::Limbo);
    activeTransactions_.erase(transaction);
    refreshWatermarksLocked();
}

void TIPManager::commitTransaction(TransactionId transaction) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TransactionStatus current = statusLocked(transaction);
    if (current == TransactionStatus::Dead || current == TransactionStatus::Committed) {
        throw std::logic_error("only an Active or Limbo transaction can commit");
    }
    const auto location = pageAndSlotFor(transaction);
    pages_.at(location.first)->setStatus(location.second, TransactionStatus::Committed);
    activeTransactions_.erase(transaction);
    interestingTransactions_.erase(transaction);
    refreshWatermarksLocked();
}

void TIPManager::markTransactionDead(TransactionId transaction) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TransactionStatus current = statusLocked(transaction);
    if (current == TransactionStatus::Committed) {
        throw std::logic_error("a Committed transaction cannot become Dead");
    }
    if (current == TransactionStatus::Dead) {
        return;
    }
    const auto location = pageAndSlotFor(transaction);
    pages_.at(location.first)->setStatus(location.second, TransactionStatus::Dead);
    activeTransactions_.erase(transaction);
    interestingTransactions_.insert(transaction);
    cleanedDeadTransactions_.erase(transaction);
    refreshWatermarksLocked();
}

TransactionStatus TIPManager::status(TransactionId transaction) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return statusLocked(transaction);
}

std::optional<TransactionStatus> TIPManager::tryStatus(TransactionId transaction) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (transaction == kNoTransaction || transaction >= nextTransaction_) {
        return std::nullopt;
    }
    return statusLocked(transaction);
}

bool TIPManager::isAllocated(TransactionId transaction) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return transaction != kNoTransaction && transaction < nextTransaction_;
}

TransactionId TIPManager::nextTransactionId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return nextTransaction_;
}

std::vector<TransactionEntry> TIPManager::transactions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<TransactionEntry> entries;
    if (nextTransaction_ <= 1) {
        return entries;
    }
    const std::size_t count = static_cast<std::size_t>(nextTransaction_ - 1);
    entries.reserve(count);
    for (TransactionId id = 1; id < nextTransaction_; ++id) {
        entries.push_back(TransactionEntry{id, statusLocked(id)});
    }
    return entries;
}

std::vector<TransactionId> TIPManager::deadTransactions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<TransactionId> dead;
    for (TransactionId id = 1; id < nextTransaction_; ++id) {
        if (statusLocked(id) == TransactionStatus::Dead &&
            cleanedDeadTransactions_.find(id) == cleanedDeadTransactions_.end()) {
            dead.push_back(id);
        }
    }
    return dead;
}

void TIPManager::markDeadCleaned(TransactionId transaction) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TransactionStatus current = statusLocked(transaction);
    if (current != TransactionStatus::Dead) {
        throw std::logic_error("only a Dead transaction can be marked cleaned");
    }
    if (!cleanedDeadTransactions_.insert(transaction).second) {
        return;
    }
    interestingTransactions_.erase(transaction);
    refreshWatermarksLocked();
}

bool TIPManager::isDeadCleaned(TransactionId transaction) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cleanedDeadTransactions_.find(transaction) != cleanedDeadTransactions_.end();
}

std::shared_ptr<Snapshot> TIPManager::acquireSnapshot(TransactionId owner) {
    std::lock_guard<std::mutex> lock(mutex_);
    const TransactionStatus ownerStatus = statusLocked(owner);
    if (ownerStatus != TransactionStatus::Active) {
        throw std::logic_error("snapshot owner must be an Active transaction");
    }

    std::vector<TransactionId> inFlight;
    for (TransactionId id = 1; id < nextTransaction_; ++id) {
        if (statusLocked(id) != TransactionStatus::Committed) {
            inFlight.push_back(id);
        }
    }

    const std::uint64_t pinId = nextSnapshotPin_;
    ++nextSnapshotPin_;
    const TransactionId horizon = nextTransaction_;
    bool pinInserted = false;
    bool ownerInserted = false;
    std::shared_ptr<Snapshot> snapshot;
    try {
        snapshotPins_.emplace(pinId, SnapshotPin{owner});
        pinInserted = true;
        snapshotOwners_.insert(owner);
        ownerInserted = true;
        snapshot.reset(new Snapshot(this, pinId, owner, horizon, std::move(inFlight)));
    } catch (...) {
        if (ownerInserted) {
            const auto ownerRange = snapshotOwners_.equal_range(owner);
            if (ownerRange.first != ownerRange.second) {
                snapshotOwners_.erase(ownerRange.first);
            }
        }
        if (pinInserted) {
            snapshotPins_.erase(pinId);
        }
        throw;
    }
    refreshWatermarksLocked();
    return snapshot;
}

Watermarks TIPManager::watermarks() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return watermarks_;
}

void TIPManager::refreshWatermarks() {
    std::lock_guard<std::mutex> lock(mutex_);
    refreshWatermarksLocked();
}

std::size_t TIPManager::transactionsPerPage() const noexcept {
    return transactionsPerPage_;
}

std::size_t TIPManager::pageCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pages_.size();
}

std::vector<std::uint8_t> TIPManager::tipPageBitmap(std::size_t pageIndex) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pageIndex >= pages_.size()) {
        throw std::out_of_range("TIP page index is out of range");
    }
    return pages_.at(pageIndex)->bitmap();
}

void TIPManager::releaseSnapshot(std::uint64_t pinId) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    auto pin = snapshotPins_.find(pinId);
    if (pin != snapshotPins_.end()) {
        const auto owner = snapshotOwners_.find(pin->second.owner);
        if (owner != snapshotOwners_.end()) {
            snapshotOwners_.erase(owner);
        }
        snapshotPins_.erase(pin);
    }
    refreshWatermarksLocked();
}

void TIPManager::refreshWatermarksLocked() {
    watermarks_.oldestActive =
        activeTransactions_.empty() ? nextTransaction_ : *activeTransactions_.begin();
    watermarks_.oldestInteresting =
        interestingTransactions_.empty() ? nextTransaction_
                                         : *interestingTransactions_.begin();
    watermarks_.oldestSnapshot =
        snapshotOwners_.empty() ? nextTransaction_ : *snapshotOwners_.begin();
    watermarks_.nextTransaction = nextTransaction_;
}

void TIPManager::ensurePageForSlot(std::size_t slotIndex) {
    const std::size_t requiredPages = (slotIndex / transactionsPerPage_) + 1;
    while (pages_.size() < requiredPages) {
        pages_.push_back(std::unique_ptr<TIPPage>(new TIPPage(transactionsPerPage_)));
    }
}

TransactionStatus TIPManager::statusLocked(TransactionId transaction) const {
    const auto location = pageAndSlotFor(transaction);
    if (location.first >= pages_.size()) {
        throw std::out_of_range("transaction is not allocated in the TIP");
    }
    return pages_.at(location.first)->status(location.second);
}

std::size_t TIPManager::slotIndexFor(TransactionId transaction) const {
    if (transaction == kNoTransaction) {
        throw std::invalid_argument("transaction zero is not a valid TIP slot");
    }
    const TransactionId zeroBased = transaction - 1;
    if (zeroBased > static_cast<TransactionId>(std::numeric_limits<std::size_t>::max())) {
        throw std::overflow_error("transaction ID does not fit in size_t");
    }
    return static_cast<std::size_t>(zeroBased);
}

std::pair<std::size_t, std::size_t>
TIPManager::pageAndSlotFor(TransactionId transaction) const {
    if (transaction == kNoTransaction || transaction >= nextTransaction_) {
        throw std::out_of_range("transaction is not allocated");
    }
    const std::size_t slotIndex = slotIndexFor(transaction);
    return {slotIndex / transactionsPerPage_, slotIndex % transactionsPerPage_};
}

}
