#include "mga/engine.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mga {

Engine::Engine(EngineOptions options)
    : tips_(options.transactionsPerTIPPage), options_(options) {
}

Engine::~Engine() {
    stopBackgroundCollection();
}

TransactionId Engine::beginTransaction(IsolationLevel isolation) {
    std::lock_guard<std::mutex> collectLock(collectMutex_);
    const TransactionId id = tips_.beginTransaction();
    std::shared_ptr<Snapshot> snapshot;
    if (isolation == IsolationLevel::Snapshot) {
        snapshot = tips_.acquireSnapshot(id);
    }
    TransactionContext context;
    context.id = id;
    context.isolation = isolation;
    context.snapshot = std::move(snapshot);
    {
        std::lock_guard<std::mutex> transactionLock(transactionsMutex_);
        transactions_.emplace(id, std::move(context));
    }
    return id;
}

void Engine::prepareTransaction(TransactionId transaction) {
    std::lock_guard<std::mutex> collectLock(collectMutex_);
    std::shared_ptr<Snapshot> releasedSnapshot;
    {
        std::lock_guard<std::mutex> transactionLock(transactionsMutex_);
        auto found = transactions_.find(transaction);
        if (found == transactions_.end()) {
            throw std::logic_error("transaction is not managed by this engine");
        }
        if (found->second.prepared) {
            throw std::logic_error("transaction is already prepared");
        }
        releasedSnapshot = std::move(found->second.snapshot);
        found->second.prepared = true;
    }
    releasedSnapshot.reset();
    tips_.prepareTransaction(transaction);
}

void Engine::commitTransaction(TransactionId transaction) {
    std::lock_guard<std::mutex> collectLock(collectMutex_);
    TransactionContext context = takeTransaction(transaction);
    releaseSnapshot(context);
    tips_.commitTransaction(transaction);
}

void Engine::markTransactionDead(TransactionId transaction) {
    std::lock_guard<std::mutex> collectLock(collectMutex_);
    TransactionContext context = takeTransaction(transaction);
    releaseSnapshot(context);
    tips_.markTransactionDead(transaction);
}

GarbageCollectionStats Engine::rollbackTransaction(TransactionId transaction,
                                                   bool collectNow) {
    markTransactionDead(transaction);
    if (collectNow) {
        return collectGarbage();
    }
    return GarbageCollectionStats{};
}

GarbageCollectionStats Engine::recoverCrashedTransactions() {
    return collectGarbage();
}

RecordId Engine::createRecord(TransactionId writer,
                              const std::vector<std::uint8_t>& payload) {
    std::lock_guard<std::mutex> collectLock(collectMutex_);
    ensureWriterActive(writer);

    RecordId assigned = 0;
    {
        std::lock_guard<std::mutex> recordLock(recordsMutex_);
        if (nextRecordId_ == std::numeric_limits<RecordId>::max()) {
            throw std::overflow_error("record ID space exhausted");
        }
        assigned = nextRecordId_;
        ++nextRecordId_;
        auto chain = std::make_shared<VersionChain>(assigned, writer, payload);
        records_.emplace(assigned, std::move(chain));
    }
    return assigned;
}

UpdateInfo Engine::updateRecord(RecordId recordId,
                                TransactionId writer,
                                const std::vector<std::uint8_t>& payload) {
    std::lock_guard<std::mutex> collectLock(collectMutex_);
    ensureWriterActive(writer);
    auto record = findRecord(recordId);
    return record->update(writer, payload);
}

std::optional<std::vector<std::uint8_t>>
Engine::readRecord(RecordId recordId, TransactionId reader) {
    auto record = findRecord(recordId);
    if (record == nullptr) {
        return std::nullopt;
    }

    TransactionContext context;
    {
        std::lock_guard<std::mutex> transactionLock(transactionsMutex_);
        auto found = transactions_.find(reader);
        if (found == transactions_.end()) {
            throw std::logic_error("reader transaction is not managed by this engine");
        }
        if (found->second.prepared) {
            throw std::logic_error("a prepared transaction cannot actively read");
        }
        context = found->second;
    }

    std::optional<std::vector<std::uint8_t>> result;
    if (context.isolation == IsolationLevel::Snapshot) {
        if (context.snapshot == nullptr) {
            throw std::logic_error("snapshot transaction has no pinned snapshot");
        }
        result = record->read(*context.snapshot);
    } else {
        ReadCommittedView view(tips_, reader);
        result = record->read(view);
    }

    if (options_.cooperativeGarbageCollectionOnRead) {
        (void)collectGarbage();
    }
    return result;
}

std::size_t Engine::recordCount() const {
    std::lock_guard<std::mutex> lock(recordsMutex_);
    return records_.size();
}

bool Engine::recordExists(RecordId recordId) const {
    std::lock_guard<std::mutex> lock(recordsMutex_);
    return records_.find(recordId) != records_.end();
}

std::size_t Engine::recordVersionCount(RecordId recordId) const {
    auto record = findRecord(recordId);
    return record == nullptr ? 0U : record->versionCount();
}

std::optional<std::vector<VersionMetadata>>
Engine::recordVersionMetadata(RecordId recordId) const {
    auto record = findRecord(recordId);
    if (record == nullptr) {
        return std::nullopt;
    }
    return record->versionMetadata();
}

GarbageCollectionStats Engine::collectGarbage() {
    std::lock_guard<std::mutex> collectLock(collectMutex_);
    GarbageCollectionStats stats;
    stats.watermarksBefore = tips_.watermarks();

    std::vector<std::shared_ptr<const VisibilityView>> snapshots;
    {
        std::lock_guard<std::mutex> transactionLock(transactionsMutex_);
        for (const auto& entry : transactions_) {
            const auto& context = entry.second;
            if (context.isolation == IsolationLevel::Snapshot &&
                context.snapshot != nullptr) {
                snapshots.push_back(context.snapshot);
            }
        }
    }

    std::vector<std::pair<RecordId, std::shared_ptr<VersionChain>>> records;
    {
        std::lock_guard<std::mutex> recordLock(recordsMutex_);
        records.reserve(records_.size());
        for (const auto& entry : records_) {
            records.emplace_back(entry.first, entry.second);
        }
    }

    ReadCommittedView latestView(tips_);
    GCContext context;
    context.oldestSnapshot = stats.watermarksBefore.oldestSnapshot;
    context.snapshots = std::move(snapshots);
    context.latestVisible = &latestView;
    context.tips = &tips_;

    std::vector<RecordId> emptyRecords;
    for (const auto& entry : records) {
        const VersionCollectResult result = entry.second->collectGarbage(context);
        ++stats.recordsScanned;
        stats.versionsReclaimed += result.versionsReclaimed;
        stats.deadVersionsReclaimed += result.deadVersionsReclaimed;
        stats.fragmentsReclaimed += result.fragmentsReclaimed;
        stats.bytesReclaimed += result.bytesReclaimed;
        if (result.recordEmpty) {
            emptyRecords.push_back(entry.first);
        }
    }

    if (!emptyRecords.empty()) {
        std::lock_guard<std::mutex> recordLock(recordsMutex_);
        for (RecordId id : emptyRecords) {
            records_.erase(id);
            ++stats.recordsRemoved;
        }
    }

    const std::vector<TransactionId> deadTransactions = tips_.deadTransactions();
    for (TransactionId dead : deadTransactions) {
        tips_.markDeadCleaned(dead);
        ++stats.deadTransactionsSwept;
    }

    stats.watermarksAfter = tips_.watermarks();
    stats.oitAdvanced =
        stats.watermarksAfter.oldestInteresting != stats.watermarksBefore.oldestInteresting;
    return stats;
}

Watermarks Engine::watermarks() const {
    return tips_.watermarks();
}

const TIPManager& Engine::tipManager() const noexcept {
    return tips_;
}

TIPManager& Engine::tipManager() noexcept {
    return tips_;
}

void Engine::startBackgroundCollection(std::chrono::milliseconds interval) {
    std::lock_guard<std::mutex> lock(backgroundMutex_);
    if (backgroundRunning_) {
        throw std::logic_error("background collection is already running");
    }
    backgroundInterval_ = interval;
    if (backgroundInterval_.count() <= 0) {
        backgroundInterval_ = std::chrono::milliseconds(1);
    }
    backgroundStop_ = false;
    backgroundRunning_ = true;
    backgroundThread_ = std::thread([this]() {
        while (true) {
            std::unique_lock<std::mutex> waitLock(backgroundMutex_);
            if (backgroundCondition_.wait_for(
                    waitLock,
                    backgroundInterval_,
                    [this]() { return backgroundStop_; })) {
                break;
            }
            waitLock.unlock();
            try {
                (void)collectGarbage();
            } catch (...) {
            }
        }
    });
}

void Engine::stopBackgroundCollection() {
    std::thread worker;
    {
        std::lock_guard<std::mutex> lock(backgroundMutex_);
        if (!backgroundRunning_) {
            return;
        }
        backgroundStop_ = true;
        backgroundCondition_.notify_all();
        worker = std::move(backgroundThread_);
    }
    if (worker.joinable()) {
        worker.join();
    }
    std::lock_guard<std::mutex> lock(backgroundMutex_);
    backgroundRunning_ = false;
    backgroundStop_ = false;
}

bool Engine::backgroundCollectionRunning() const {
    std::lock_guard<std::mutex> lock(backgroundMutex_);
    return backgroundRunning_;
}

Engine::TransactionContext Engine::takeTransaction(TransactionId transaction) {
    std::lock_guard<std::mutex> transactionLock(transactionsMutex_);
    auto found = transactions_.find(transaction);
    if (found == transactions_.end()) {
        throw std::logic_error("transaction is not managed by this engine");
    }
    TransactionContext context = std::move(found->second);
    transactions_.erase(found);
    return context;
}

void Engine::releaseSnapshot(TransactionContext& context) {
    context.snapshot.reset();
}

void Engine::ensureWriterActive(TransactionId writer) const {
    {
        std::lock_guard<std::mutex> transactionLock(transactionsMutex_);
        auto found = transactions_.find(writer);
        if (found == transactions_.end()) {
            throw std::logic_error("writer transaction is not managed by this engine");
        }
        if (found->second.prepared) {
            throw std::logic_error("a prepared transaction cannot modify records");
        }
    }
    if (tips_.status(writer) != TransactionStatus::Active) {
        throw std::logic_error("writer transaction is not Active");
    }
}

std::shared_ptr<VersionChain> Engine::findRecord(RecordId recordId) const {
    std::lock_guard<std::mutex> lock(recordsMutex_);
    auto found = records_.find(recordId);
    return found == records_.end() ? nullptr : found->second;
}

}
