#include "mga/version_chain.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mga {

VersionChain::VersionChain(RecordId recordId,
                           TransactionId creator,
                           std::vector<std::uint8_t> initialPayload)
    : recordId_(recordId), headCreator_(creator), headPayload_(std::move(initialPayload)) {
    if (creator == kNoTransaction) {
        throw std::invalid_argument("a record version needs a creator transaction");
    }
    head_ = std::make_shared<Node>();
    head_->creator = creator;
}

RecordId VersionChain::recordId() const noexcept {
    return recordId_;
}

bool VersionChain::valid() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return valid_;
}

std::size_t VersionChain::versionCount() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::size_t count = 0;
    for (const Node* node = head_.get(); node != nullptr; node = node->older.get()) {
        ++count;
    }
    return count;
}

TransactionId VersionChain::headCreator() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return headCreator_;
}

std::vector<std::uint8_t> VersionChain::newestPayload() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (!valid_) {
        throw std::logic_error("record has no live version");
    }
    return headPayload_;
}

std::optional<std::vector<std::uint8_t>>
VersionChain::read(const VisibilityView& view) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    if (!valid_) {
        return std::nullopt;
    }

    std::vector<std::uint8_t> payload = headPayload_;
    std::shared_ptr<Node> node = head_;
    while (node != nullptr) {
        if (view.canSee(node->creator)) {
            return payload;
        }
        if (node->older == nullptr) {
            break;
        }
        payload = node->deltaToOlder.apply(payload);
        node = node->older;
    }
    return std::nullopt;
}

UpdateInfo VersionChain::update(TransactionId writer,
                                const std::vector<std::uint8_t>& newPayload) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (!valid_) {
        throw std::logic_error("cannot update a record with no live version");
    }
    if (writer == kNoTransaction) {
        throw std::invalid_argument("an update needs a writer transaction");
    }

    DeltaPatch delta = DeltaPatch::create(headPayload_, newPayload);
    const DeltaInfo info = delta.info();

    std::shared_ptr<Node> next = std::make_shared<Node>();
    next->creator = writer;
    next->older = head_;
    next->deltaToOlder = std::move(delta);
    head_ = std::move(next);
    headCreator_ = writer;
    headPayload_ = newPayload;

    std::size_t count = 0;
    for (const Node* node = head_.get(); node != nullptr; node = node->older.get()) {
        ++count;
    }
    return UpdateInfo{info.encodedSize, info.literalBytes, count};
}

std::vector<VersionMetadata> VersionChain::versionMetadata() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<VersionMetadata> result;
    if (!valid_) {
        return result;
    }
    bool first = true;
    for (const Node* node = head_.get(); node != nullptr; node = node->older.get()) {
        VersionMetadata metadata;
        metadata.creator = node->creator;
        metadata.deltaBytes = node->deltaToOlder.size();
        metadata.head = first;
        if (!node->deltaToOlder.empty()) {
            metadata.literalBytes = node->deltaToOlder.info().literalBytes;
        }
        result.push_back(metadata);
        first = false;
    }
    return result;
}

VersionCollectResult VersionChain::collectGarbage(const GCContext& context) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    VersionCollectResult result;
    if (!valid_) {
        result.recordEmpty = true;
        return result;
    }

    std::vector<std::shared_ptr<Node>> nodes;
    for (std::shared_ptr<Node> node = head_; node != nullptr; node = node->older) {
        nodes.push_back(node);
    }
    result.versionsBefore = nodes.size();
    if (nodes.empty()) {
        valid_ = false;
        result.recordEmpty = true;
        return result;
    }

    std::vector<std::vector<std::uint8_t>> payloads;
    payloads.reserve(nodes.size());
    payloads.push_back(headPayload_);
    for (std::size_t index = 1; index < nodes.size(); ++index) {
        payloads.push_back(nodes[index - 1]->deltaToOlder.apply(payloads[index - 1]));
    }

    std::size_t protectedDepth = 0;

    auto protectVisibleTarget = [&](const VisibilityView& view) {
        for (std::size_t index = 0; index < nodes.size(); ++index) {
            if (view.canSee(nodes[index]->creator)) {
                protectedDepth = std::max(protectedDepth, index);
                return;
            }
        }
    };

    for (const auto& snapshot : context.snapshots) {
        if (snapshot != nullptr) {
            protectVisibleTarget(*snapshot);
        }
    }
    if (context.latestVisible != nullptr) {
        protectVisibleTarget(*context.latestVisible);
    }

    std::vector<std::size_t> retained;
    retained.reserve(protectedDepth + 1U);
    std::vector<bool> dead(nodes.size(), false);
    for (std::size_t index = 0; index <= protectedDepth; ++index) {
        const TransactionId creator = nodes[index]->creator;
        dead[index] =
            context.tips != nullptr &&
            context.tips->tryStatus(creator).value_or(TransactionStatus::Active) ==
                TransactionStatus::Dead;
        if (dead[index]) {
            continue;
        }
        retained.push_back(index);
    }
    for (std::size_t index = protectedDepth + 1U; index < nodes.size(); ++index) {
        const TransactionId creator = nodes[index]->creator;
        dead[index] =
            context.tips != nullptr &&
            context.tips->tryStatus(creator).value_or(TransactionStatus::Active) ==
                TransactionStatus::Dead;
    }
    for (bool isDead : dead) {
        if (isDead) {
            ++result.deadVersionsReclaimed;
        }
    }

    std::size_t bytesBefore = headPayload_.capacity();
    for (const auto& node : nodes) {
        bytesBefore += nodeStorageEstimate(*node);
    }

    if (retained.size() == nodes.size()) {
        result.versionsAfter = result.versionsBefore;
        return result;
    }

    if (retained.empty()) {
        const std::size_t bytesAfter = 0U;
        result.versionsReclaimed = nodes.size();
        result.fragmentsReclaimed = nodes.size();
        result.bytesReclaimed =
            bytesBefore > bytesAfter ? bytesBefore - bytesAfter : 0U;
        head_.reset();
        headPayload_.clear();
        headCreator_ = kNoTransaction;
        valid_ = false;
        result.recordEmpty = true;
        return result;
    }

    std::shared_ptr<Node> rebuiltOlder;
    std::size_t rebuiltOlderIndex = 0;
    for (std::size_t cursor = retained.size(); cursor > 0; --cursor) {
        const std::size_t index = retained[cursor - 1U];
        std::shared_ptr<Node> rebuilt = std::make_shared<Node>();
        rebuilt->creator = nodes[index]->creator;
        rebuilt->older = rebuiltOlder;
        if (rebuiltOlder != nullptr) {
            rebuilt->deltaToOlder =
                DeltaPatch::create(payloads[rebuiltOlderIndex], payloads[index]);
        }
        rebuiltOlder = std::move(rebuilt);
        rebuiltOlderIndex = index;
    }

    head_ = std::move(rebuiltOlder);
    headCreator_ = nodes[retained.front()]->creator;
    headPayload_ = std::move(payloads[retained.front()]);

    std::size_t bytesAfter = headPayload_.capacity();
    for (const Node* node = head_.get(); node != nullptr; node = node->older.get()) {
        bytesAfter += nodeStorageEstimate(*node);
    }

    result.versionsAfter = retained.size();
    result.versionsReclaimed = nodes.size() - retained.size();
    result.fragmentsReclaimed = result.versionsReclaimed;
    result.bytesReclaimed = bytesBefore > bytesAfter ? bytesBefore - bytesAfter : 0U;
    return result;
}

std::size_t VersionChain::nodeStorageEstimate(const Node& node) noexcept {
    const std::size_t base = sizeof(Node);
    if (node.deltaToOlder.size() > std::numeric_limits<std::size_t>::max() - base) {
        return std::numeric_limits<std::size_t>::max();
    }
    return base + node.deltaToOlder.size();
}

}
