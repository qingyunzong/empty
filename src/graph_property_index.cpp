#include "gpi/graph_property_index.hpp"

#include "coding.hpp"
#include "snapshot.hpp"
#include "storage.hpp"
#include "wal.hpp"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <unordered_set>

namespace gpi {

namespace {

using detail::appendU32;
using detail::appendU64;
using detail::appendU8;
using detail::appendString;
using detail::appendValue;
using detail::ByteReader;
using detail::PrimaryTable;
using detail::SecondaryIndex;

void appendMutationPayload(const Mutation& mutation, std::string& output);

void encodeSinglePutPayload(VertexId vertex, std::string_view key, const Value& value,
                           std::string& output) {
    output.clear();
    appendU32(output, 1);
    appendU8(output, static_cast<std::uint8_t>(Mutation::Type::Put));
    appendU64(output, vertex);
    appendString(output, key);
    appendValue(output, value);
}

void encodeBatchPayload(const std::vector<Mutation>& mutations, std::string& output) {
    output.clear();
    appendU32(output, static_cast<std::uint32_t>(mutations.size()));
    for (const Mutation& mutation : mutations) {
        appendMutationPayload(mutation, output);
    }
}

void appendMutationPayload(const Mutation& mutation, std::string& output) {
    appendU8(output, static_cast<std::uint8_t>(mutation.type));
    appendU64(output, mutation.vertex);
    switch (mutation.type) {
        case Mutation::Type::Put:
            appendString(output, mutation.key);
            appendValue(output, mutation.value);
            break;
        case Mutation::Type::EraseProperty:
            appendString(output, mutation.key);
            break;
        case Mutation::Type::EraseVertex:
            break;
    }
}

void encodeSingleMutationPayload(const Mutation& mutation, std::string& output) {
    output.clear();
    appendU32(output, 1);
    appendMutationPayload(mutation, output);
}

std::vector<Mutation> decodeBatchPayload(std::string_view payload) {
    ByteReader reader(payload);
    const std::uint32_t count = reader.readU32();
    std::vector<Mutation> mutations;
    mutations.reserve(std::min<std::uint32_t>(count, static_cast<std::uint32_t>(payload.size())));

    for (std::uint32_t index = 0; index < count; ++index) {
        Mutation mutation;
        const auto type = static_cast<Mutation::Type>(reader.readU8());
        mutation.type = type;
        mutation.vertex = reader.readU64();
        switch (type) {
            case Mutation::Type::Put:
                mutation.key = reader.readString();
                mutation.value = reader.readValue();
                break;
            case Mutation::Type::EraseProperty:
                mutation.key = reader.readString();
                break;
            case Mutation::Type::EraseVertex:
                break;
            default:
                throw CorruptionError("unknown batch mutation type");
        }
        mutations.push_back(std::move(mutation));
    }
    return mutations;
}

}  // namespace

class Index::Impl {
public:
    explicit Impl(Config config) : config_(std::move(config)) {}

    ~Impl() {
        close();
    }

    void initialize() {
        detail::createDirectoryIfNeeded(config_.directory, config_.create_directory);
        lock_fd_ = detail::acquireDirectoryLock(config_.directory);

        try {
            wal_ = detail::WalLog::open(config_.directory + "/gpi.wal",
                                        config_.fsync_on_commit);

            if (auto snapshot = detail::loadSnapshot(config_.directory)) {
                snapshot_sequence_ = snapshot->sequence;
                primary_ = std::move(snapshot->primary);
                rebuildIndexLocked();
            }

            wal_->setSequenceBase(snapshot_sequence_);
            wal_->replay([this](std::uint64_t sequence, const std::string& payload) {
                if (sequence <= snapshot_sequence_) return;
                std::vector<Mutation> mutations = decodeBatchPayload(payload);
                for (const Mutation& mutation : mutations) {
                    applyMutationLocked(mutation);
                }
            });

            committed_sequence_ = wal_->lastSequence();
        } catch (...) {
            wal_.reset();
            detail::releaseDirectoryLock(lock_fd_);
            lock_fd_ = -1;
            throw;
        }
    }

    bool put(VertexId vertex, std::string key, Value value) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        ensureOpenLocked();

        encodeSinglePutPayload(vertex, key, value, encode_buffer_);
        const std::uint64_t sequence = wal_->appendBatch(encode_buffer_);

        applyPutLocked(vertex, std::move(key), std::move(value));
        ++committed_batches_;
        ++committed_mutations_;
        committed_sequence_ = sequence;
        maybeCheckpointLocked();
        return true;
    }

    bool eraseProperty(VertexId vertex, std::string key) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        ensureOpenLocked();

        const auto existing_vertex = primary_.find(vertex);
        if (existing_vertex == primary_.end() ||
            existing_vertex->second.find(key) == nullptr) {
            return false;
        }

        Mutation mutation{Mutation::Type::EraseProperty, vertex, std::move(key), Value()};
        encodeSingleMutationPayload(mutation, encode_buffer_);
        const std::uint64_t sequence = wal_->appendBatch(encode_buffer_);

        applyMutationLocked(mutation);
        ++committed_batches_;
        ++committed_mutations_;
        committed_sequence_ = sequence;
        maybeCheckpointLocked();
        return true;
    }

    bool eraseVertex(VertexId vertex) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        ensureOpenLocked();

        if (primary_.find(vertex) == primary_.end()) return false;

        Mutation mutation{Mutation::Type::EraseVertex, vertex, {}, Value()};
        encodeSingleMutationPayload(mutation, encode_buffer_);
        const std::uint64_t sequence = wal_->appendBatch(encode_buffer_);

        applyMutationLocked(mutation);
        ++committed_batches_;
        ++committed_mutations_;
        committed_sequence_ = sequence;
        maybeCheckpointLocked();
        return true;
    }

    std::size_t commit(WriteBatch& batch) {
        if (batch.empty()) return 0;

        std::unique_lock<std::shared_mutex> lock(mutex_);
        ensureOpenLocked();

        encodeBatchPayload(batch.mutations(), encode_buffer_);
        const std::uint64_t sequence = wal_->appendBatch(encode_buffer_);

        for (const Mutation& mutation : batch.mutations()) {
            applyMutationLocked(mutation);
        }

        committed_batches_ += batch.size();
        committed_mutations_ += batch.size();
        committed_sequence_ = sequence;
        maybeCheckpointLocked();
        return batch.size();
    }

    bool get(VertexId vertex, const std::string& key, Value& output) const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        const auto vertex_it = primary_.find(vertex);
        if (vertex_it == primary_.end()) return false;
        const Value* property = vertex_it->second.find(key);
        if (property == nullptr) return false;
        output = *property;
        return true;
    }

    bool hasVertex(VertexId vertex) const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        return primary_.find(vertex) != primary_.end();
    }

    PropertyMap properties(VertexId vertex) const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        const auto vertex_it = primary_.find(vertex);
        if (vertex_it == primary_.end()) return {};
        return vertex_it->second.toPropertyMap();
    }

    std::vector<VertexId> vertices() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        std::vector<VertexId> result;
        result.reserve(primary_.size());
        for (const auto& [vertex, properties] : primary_) {
            result.push_back(vertex);
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    std::vector<VertexId> find(const std::string& key, const Value& value) const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        const detail::IndexKey index_key = detail::makeIndexKey(key, value);
        const auto index_it = secondary_.find(index_key);
        if (index_it == secondary_.end()) return {};

        return index_it->second.toVector();
    }

    std::vector<IndexEntry> indexEntries() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        std::vector<IndexEntry> result;
        result.reserve(secondary_.size());
        for (const auto& [index_key, postings] : secondary_) {
            IndexEntry entry{index_key.key, index_key.value, postings.toVector()};
            result.push_back(std::move(entry));
        }
        std::sort(result.begin(), result.end(),
                  [](const IndexEntry& left, const IndexEntry& right) {
                      if (left.key != right.key) return left.key < right.key;
                      return left.value.canonical() < right.value.canonical();
                  });
        return result;
    }

    Stats stats() const {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        Stats result;
        result.vertices = primary_.size();
        result.properties = property_count_;
        result.index_keys = bucket_count_;
        result.index_postings = posting_count_;
        result.committed_batches = committed_batches_;
        result.committed_mutations = committed_mutations_;
        result.wal_bytes = wal_ ? wal_->bytes() : 0;
        result.checkpoints = checkpoint_count_;
        return result;
    }

    void checkpoint() {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        ensureOpenLocked();
        checkpointLocked();
    }

    void sync() {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        ensureOpenLocked();
        wal_->sync();
    }

    void close() {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        if (closed_) return;
        closed_ = true;
        if (wal_) wal_->close();
        if (lock_fd_ >= 0) {
            detail::releaseDirectoryLock(lock_fd_);
            lock_fd_ = -1;
        }
    }

private:
    void ensureOpenLocked() const {
        if (closed_) throw StorageError("graph property index is closed");
    }

    void rebuildIndexLocked() {
        secondary_.clear();
        property_count_ = 0;
        for (const auto& [vertex, properties] : primary_) {
            property_count_ += properties.size();
            properties.forEach([&](const std::string& key, const Value& value) {
                detail::IndexKey index_key = detail::makeIndexKey(key, value);
                auto [index_it, inserted] = secondary_.try_emplace(std::move(index_key));
                index_it->second.insert(vertex);
                (void)inserted;
            });
        }
        bucket_count_ = static_cast<std::uint64_t>(secondary_.size());
        posting_count_ = property_count_;
    }

    void addPostingLocked(std::string_view key, const Value& value, VertexId vertex) {
        detail::IndexKey index_key = detail::makeIndexKey(key, value);
        auto index_it = secondary_.find(index_key);
        if (index_it == secondary_.end()) {
            index_it = secondary_.emplace(std::move(index_key), detail::PostingList{}).first;
            ++bucket_count_;
        }
        if (index_it->second.insert(vertex)) ++posting_count_;
    }

    void removePostingLocked(std::string_view key, const Value& value, VertexId vertex) {
        detail::IndexKey index_key = detail::makeIndexKey(key, value);
        auto index_it = secondary_.find(index_key);
        if (index_it == secondary_.end()) return;
        if (index_it->second.erase(vertex)) --posting_count_;
        if (index_it->second.empty()) {
            secondary_.erase(index_it);
            --bucket_count_;
        }
    }

    void applyPutLocked(VertexId vertex, std::string key, Value value) {
        auto [vertex_it, vertex_inserted] = primary_.try_emplace(vertex);
        (void)vertex_inserted;
        detail::VertexProperties& properties = vertex_it->second;

        const Value* existing = properties.find(key);
        if (existing != nullptr) {
            removePostingLocked(key, *existing, vertex);
            addPostingLocked(key, value, vertex);
            properties.put(std::move(key), std::move(value));
        } else {
            addPostingLocked(key, value, vertex);
            properties.put(std::move(key), std::move(value));
            ++property_count_;
        }
    }

    void applyErasePropertyLocked(VertexId vertex, const std::string& key) {
        const auto vertex_it = primary_.find(vertex);
        if (vertex_it == primary_.end()) return;
        detail::VertexProperties& properties = vertex_it->second;
        const Value* value = properties.find(key);
        if (value == nullptr) return;

        removePostingLocked(key, *value, vertex);
        properties.erase(key);
        --property_count_;
        if (properties.empty()) primary_.erase(vertex_it);
    }

    void applyEraseVertexLocked(VertexId vertex) {
        const auto vertex_it = primary_.find(vertex);
        if (vertex_it == primary_.end()) return;

        vertex_it->second.forEach([&](const std::string& key, const Value& value) {
            removePostingLocked(key, value, vertex);
        });
        property_count_ -= static_cast<std::uint64_t>(vertex_it->second.size());
        primary_.erase(vertex_it);
    }

    void applyMutationLocked(const Mutation& mutation) {
        switch (mutation.type) {
            case Mutation::Type::Put:
                applyPutLocked(mutation.vertex, mutation.key, mutation.value);
                break;
            case Mutation::Type::EraseProperty:
                applyErasePropertyLocked(mutation.vertex, mutation.key);
                break;
            case Mutation::Type::EraseVertex:
                applyEraseVertexLocked(mutation.vertex);
                break;
        }
    }

    void checkpointLocked() {
        detail::writeSnapshot(config_.directory, wal_->lastSequence(), primary_,
                              config_.fsync_on_checkpoint);
        wal_->resetAfterCheckpoint();
        if (config_.fsync_on_checkpoint) wal_->sync();
        ++checkpoint_count_;
    }

    void maybeCheckpointLocked() {
        if (config_.checkpoint_bytes_threshold != 0 &&
            wal_->bytes() >= config_.checkpoint_bytes_threshold) {
            checkpointLocked();
        }
    }

    Config config_;
    int lock_fd_ = -1;
    bool closed_ = false;
    mutable std::shared_mutex mutex_;
    std::unique_ptr<detail::WalLog> wal_;
    std::string encode_buffer_;

    PrimaryTable primary_;
    SecondaryIndex secondary_;

    std::uint64_t snapshot_sequence_ = 0;
    std::uint64_t committed_sequence_ = 0;
    std::uint64_t property_count_ = 0;
    std::uint64_t bucket_count_ = 0;
    std::uint64_t posting_count_ = 0;
    std::uint64_t committed_batches_ = 0;
    std::uint64_t committed_mutations_ = 0;
    std::uint64_t checkpoint_count_ = 0;
};

Index::Index() = default;

Index::~Index() {
    if (impl_) impl_->close();
}

std::unique_ptr<Index> Index::open(const Config& config) {
    auto implementation = std::make_unique<Impl>(config);
    implementation->initialize();
    auto index = std::unique_ptr<Index>(new Index());
    index->impl_ = std::move(implementation);
    return index;
}

bool Index::put(VertexId vertex, std::string key, Value value) {
    return impl_->put(vertex, std::move(key), std::move(value));
}

bool Index::eraseProperty(VertexId vertex, std::string key) {
    return impl_->eraseProperty(vertex, std::move(key));
}

bool Index::eraseVertex(VertexId vertex) {
    return impl_->eraseVertex(vertex);
}

std::size_t Index::commit(WriteBatch& batch) {
    return impl_->commit(batch);
}

bool Index::get(VertexId vertex, const std::string& key, Value& output) const {
    return impl_->get(vertex, key, output);
}

bool Index::hasVertex(VertexId vertex) const {
    return impl_->hasVertex(vertex);
}

PropertyMap Index::properties(VertexId vertex) const {
    return impl_->properties(vertex);
}

std::vector<VertexId> Index::vertices() const {
    return impl_->vertices();
}

std::vector<VertexId> Index::find(const std::string& key, const Value& value) const {
    return impl_->find(key, value);
}

std::vector<VertexId> Index::find(const std::string& key, std::string_view value) const {
    return impl_->find(key, Value(std::string(value)));
}

std::vector<IndexEntry> Index::indexEntries() const {
    return impl_->indexEntries();
}

Stats Index::stats() const {
    return impl_->stats();
}

void Index::checkpoint() {
    impl_->checkpoint();
}

void Index::sync() {
    impl_->sync();
}

void Index::close() {
    impl_->close();
}

}  // namespace gpi
