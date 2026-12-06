#ifndef MGA_VERSION_CHAIN_HPP
#define MGA_VERSION_CHAIN_HPP

#include "mga/delta.hpp"
#include "mga/tip.hpp"
#include "mga/visibility.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <vector>

namespace mga {

struct UpdateInfo {
    std::size_t deltaBytes = 0;
    std::size_t literalBytes = 0;
    std::size_t versionCount = 0;
};

struct VersionMetadata {
    TransactionId creator = kNoTransaction;
    std::size_t deltaBytes = 0;
    std::size_t literalBytes = 0;
    bool head = false;
};

struct GCContext {
    TransactionId oldestSnapshot = 1;
    std::vector<std::shared_ptr<const VisibilityView>> snapshots;
    const VisibilityView* latestVisible = nullptr;
    const TIPManager* tips = nullptr;
};

struct VersionCollectResult {
    bool recordEmpty = false;
    std::size_t versionsBefore = 0;
    std::size_t versionsAfter = 0;
    std::size_t versionsReclaimed = 0;
    std::size_t deadVersionsReclaimed = 0;
    std::size_t fragmentsReclaimed = 0;
    std::size_t bytesReclaimed = 0;
};

class VersionChain {
public:
    VersionChain(RecordId recordId,
                 TransactionId creator,
                 std::vector<std::uint8_t> initialPayload);

    VersionChain(const VersionChain&) = delete;
    VersionChain& operator=(const VersionChain&) = delete;

    [[nodiscard]] RecordId recordId() const noexcept;
    [[nodiscard]] bool valid() const;
    [[nodiscard]] std::size_t versionCount() const;
    [[nodiscard]] TransactionId headCreator() const;
    [[nodiscard]] std::vector<std::uint8_t> newestPayload() const;

    [[nodiscard]] std::optional<std::vector<std::uint8_t>>
    read(const VisibilityView& view) const;

    [[nodiscard]] UpdateInfo update(TransactionId writer,
                                    const std::vector<std::uint8_t>& newPayload);

    [[nodiscard]] std::vector<VersionMetadata> versionMetadata() const;
    [[nodiscard]] VersionCollectResult collectGarbage(const GCContext& context);

private:
    struct Node {
        TransactionId creator = kNoTransaction;
        std::shared_ptr<Node> older;
        DeltaPatch deltaToOlder;
    };

    static std::size_t nodeStorageEstimate(const Node& node) noexcept;

    mutable std::shared_mutex mutex_;
    RecordId recordId_;
    bool valid_ = true;
    TransactionId headCreator_ = kNoTransaction;
    std::vector<std::uint8_t> headPayload_;
    std::shared_ptr<Node> head_;
};

}

#endif
