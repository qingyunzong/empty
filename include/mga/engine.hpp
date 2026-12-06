#ifndef MGA_ENGINE_HPP
#define MGA_ENGINE_HPP

#include "mga/tip.hpp"
#include "mga/version_chain.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mga {

enum class IsolationLevel {
    Snapshot,
    ReadCommitted
};

struct EngineOptions {
    std::size_t transactionsPerTIPPage = 16384;
    bool cooperativeGarbageCollectionOnRead = true;
};

struct GarbageCollectionStats {
    Watermarks watermarksBefore;
    Watermarks watermarksAfter;
    std::size_t recordsScanned = 0;
    std::size_t recordsRemoved = 0;
    std::size_t versionsReclaimed = 0;
    std::size_t deadVersionsReclaimed = 0;
    std::size_t fragmentsReclaimed = 0;
    std::size_t bytesReclaimed = 0;
    std::size_t deadTransactionsSwept = 0;
    bool oitAdvanced = false;
};

class Engine {
public:
    explicit Engine(EngineOptions options = EngineOptions{});
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&) = delete;
    Engine& operator=(Engine&&) = delete;

    TransactionId beginTransaction(IsolationLevel isolation = IsolationLevel::Snapshot);
    void prepareTransaction(TransactionId transaction);
    void commitTransaction(TransactionId transaction);
    void markTransactionDead(TransactionId transaction);
    [[nodiscard]] GarbageCollectionStats rollbackTransaction(
        TransactionId transaction,
        bool collectNow = true);
    [[nodiscard]] GarbageCollectionStats recoverCrashedTransactions();

    [[nodiscard]] RecordId createRecord(TransactionId writer,
                                       const std::vector<std::uint8_t>& payload);
    [[nodiscard]] UpdateInfo updateRecord(RecordId recordId,
                                         TransactionId writer,
                                         const std::vector<std::uint8_t>& payload);

    [[nodiscard]] std::optional<std::vector<std::uint8_t>>
    readRecord(RecordId recordId, TransactionId reader);

    [[nodiscard]] std::size_t recordCount() const;
    [[nodiscard]] bool recordExists(RecordId recordId) const;
    [[nodiscard]] std::size_t recordVersionCount(RecordId recordId) const;
    [[nodiscard]] std::optional<std::vector<VersionMetadata>>
    recordVersionMetadata(RecordId recordId) const;

    [[nodiscard]] GarbageCollectionStats collectGarbage();

    [[nodiscard]] Watermarks watermarks() const;
    [[nodiscard]] const TIPManager& tipManager() const noexcept;
    [[nodiscard]] TIPManager& tipManager() noexcept;

    void startBackgroundCollection(std::chrono::milliseconds interval);
    void stopBackgroundCollection();
    [[nodiscard]] bool backgroundCollectionRunning() const;

private:
    struct TransactionContext {
        TransactionId id = kNoTransaction;
        IsolationLevel isolation = IsolationLevel::Snapshot;
        bool prepared = false;
        std::shared_ptr<Snapshot> snapshot;
    };

    [[nodiscard]] TransactionContext takeTransaction(TransactionId transaction);
    void releaseSnapshot(TransactionContext& context);
    void ensureWriterActive(TransactionId writer) const;
    [[nodiscard]] std::shared_ptr<VersionChain> findRecord(RecordId recordId) const;

    TIPManager tips_;
    mutable std::mutex collectMutex_;
    mutable std::mutex transactionsMutex_;
    mutable std::mutex recordsMutex_;
    std::unordered_map<TransactionId, TransactionContext> transactions_;
    std::unordered_map<RecordId, std::shared_ptr<VersionChain>> records_;
    RecordId nextRecordId_ = 1;
    EngineOptions options_;

    mutable std::mutex backgroundMutex_;
    std::condition_variable backgroundCondition_;
    std::thread backgroundThread_;
    bool backgroundRunning_ = false;
    bool backgroundStop_ = false;
    std::chrono::milliseconds backgroundInterval_{100};
};

}

#endif
