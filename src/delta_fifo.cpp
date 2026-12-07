#include "gsb/cp/delta_fifo.hpp"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <set>
#include <utility>

namespace gsb::cp {

DeltaFIFO::DeltaFIFO(KeyFunc key_func, IKeyLister* known_objects)
    : key_func_(std::move(key_func)), known_objects_(known_objects) {}

void DeltaFIFO::setKnownObjects(IKeyLister* known_objects) {
    std::lock_guard<std::mutex> lock(mutex_);
    known_objects_ = known_objects;
}

void DeltaFIFO::push(DeltaType type, const Object& object, bool final_state_unknown) {
    std::lock_guard<std::mutex> lock(mutex_);
    queueActionLocked(type, object, final_state_unknown);
}

void DeltaFIFO::add(const Object& object) {
    push(DeltaType::Added, object, false);
}

void DeltaFIFO::update(const Object& object) {
    push(DeltaType::Updated, object, false);
}

void DeltaFIFO::remove(const Object& object) {
    push(DeltaType::Deleted, object, false);
}

Deltas DeltaFIFO::compressConsecutiveDeletes(Deltas deltas) {
    Deltas compressed;
    compressed.reserve(deltas.size());
    for (Delta& delta : deltas) {
        if (delta.type == DeltaType::Deleted && !compressed.empty() &&
            compressed.back().type == DeltaType::Deleted) {
            // Collapse the consecutive delete run; the arriving delta carries
            // the newest revision/state, so replace the retained record.
            compressed.back() = std::move(delta);
        } else {
            compressed.push_back(std::move(delta));
        }
    }
    return compressed;
}

void DeltaFIFO::queueActionLocked(DeltaType type, const Object& object,
                                 bool final_state_unknown) {
    const ObjectKey key = key_func_(object);

    Delta delta;
    delta.type = type;
    delta.object = object;
    delta.finalStateUnknown = final_state_unknown;
    delta.sequence = ++sequence_counter_;

    Deltas& slice = items_[key];
    slice.push_back(std::move(delta));
    slice = compressConsecutiveDeletes(std::move(slice));

    if (std::find(queue_.begin(), queue_.end(), key) == queue_.end()) {
        queue_.push_back(key);
    }
    cond_.notify_all();
}

ReplaceReport DeltaFIFO::replace(const std::vector<Object>& snapshot,
                                 const std::string& resource_version) {
    std::lock_guard<std::mutex> lock(mutex_);

    ReplaceReport report;
    report.resource_version = resource_version;

    std::set<std::string> listed_keys;
    for (const Object& object : snapshot) {
        const ObjectKey key = key_func_(object);
        listed_keys.insert(key.str());
        queueActionLocked(DeltaType::Sync, object, false);
        ++report.synced;
    }

    if (known_objects_ != nullptr) {
        const std::vector<ObjectKey> known_keys = known_objects_->listKeys();
        for (const ObjectKey& key : known_keys) {
            if (listed_keys.find(key.str()) != listed_keys.end()) {
                continue;
            }
            Object last_known;
            if (!known_objects_->getByKey(key, last_known)) {
                continue;
            }
            // The object was present in the local cache but absent from the
            // authoritative relist: it disappeared during the 410 gap. Emit a
            // tombstone carrying the last known state so cleanup still runs.
            report.tombstone_keys.push_back(key);
            ++report.tombstones;
            queueActionLocked(DeltaType::Deleted, last_known, true);
        }
    }

    cond_.notify_all();
    return report;
}

void DeltaFIFO::resync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (known_objects_ == nullptr) {
        return;
    }

    const std::vector<ObjectKey> keys = known_objects_->listKeys();
    for (const ObjectKey& key : keys) {
        // Pending slice exists: either waiting in queue_ or being retried.
        // Do not inject a duplicate Sync for a key with live queued updates.
        if (items_.find(key) != items_.end()) {
            continue;
        }
        Object object;
        if (!known_objects_->getByKey(key, object)) {
            continue;
        }
        queueActionLocked(DeltaType::Sync, object, false);
    }
}

PopOutcome DeltaFIFO::popOnce(const PopCallback& callback) {
    ObjectKey key;
    Deltas batch;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            PopOutcome outcome;
            outcome.kind = PopOutcome::Kind::Closed;
            outcome.pending_keys = pendingKeyCountLocked();
            return outcome;
        }
        if (queue_.empty()) {
            return PopOutcome{};
        }

        key = queue_.front();
        queue_.pop_front();

        auto item_it = items_.find(key);
        if (item_it == items_.end()) {
            // Invariant violation (queue key without slice); skip safely.
            return PopOutcome{};
        }
        batch = std::move(item_it->second);
        items_.erase(item_it);
    }

    ProcessResult result;
    try {
        result = callback(batch);
    } catch (const std::exception& ex) {
        result = ProcessResult::failure(std::string("Pop callback threw: ") + ex.what());
    } catch (...) {
        result = ProcessResult::failure("Pop callback threw an unknown exception");
    }

    if (result.ok) {
        // Any increments that arrived while the callback ran were accumulated
        // into a fresh slice and the key was re-enqueued at the tail by
        // queueActionLocked; they remain for the next Pop.
        PopOutcome outcome;
        outcome.kind = PopOutcome::Kind::Popped;
        outcome.key = key;
        outcome.batch = std::move(batch);
        outcome.pending_keys = pendingKeyCount();
        return outcome;
    }

    // Retry path: merge the failed batch ahead of every increment that arrived
    // during callback execution, compress canonical delete runs, then put the
    // key back at the front of the global FIFO.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Deltas requeued = std::move(batch);

        auto concurrent_it = items_.find(key);
        if (concurrent_it != items_.end()) {
            requeued.insert(requeued.end(),
                            std::make_move_iterator(concurrent_it->second.begin()),
                            std::make_move_iterator(concurrent_it->second.end()));
            items_.erase(concurrent_it);
        }

        requeued = compressConsecutiveDeletes(std::move(requeued));
        items_[key] = std::move(requeued);

        queue_.erase(std::remove(queue_.begin(), queue_.end(), key), queue_.end());
        queue_.push_front(key);
        cond_.notify_all();
    }

    PopOutcome outcome;
    outcome.kind = PopOutcome::Kind::Retried;
    outcome.key = key;
    outcome.error = result.error;
    outcome.pending_keys = pendingKeyCount();
    return outcome;
}

PopOutcome DeltaFIFO::pop(const PopCallback& callback, const StopToken* stop) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        // Bounded wait so an external StopToken (which cannot signal this
        // condition variable by itself) is observed promptly.
        while (!closed_ && queue_.empty() &&
               (stop == nullptr || !stop->stopped())) {
            cond_.wait_for(lock, std::chrono::milliseconds(50));
        }
        if (closed_) {
            PopOutcome outcome;
            outcome.kind = PopOutcome::Kind::Closed;
            outcome.pending_keys = pendingKeyCountLocked();
            return outcome;
        }
        if (stop != nullptr && stop->stopped() && queue_.empty()) {
            PopOutcome outcome;
            outcome.kind = PopOutcome::Kind::Stopped;
            return outcome;
        }
    }
    return popOnce(callback);
}

void DeltaFIFO::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    cond_.notify_all();
}

std::size_t DeltaFIFO::pendingKeyCountLocked() const {
    return items_.size();
}

std::size_t DeltaFIFO::pendingKeyCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pendingKeyCountLocked();
}

std::size_t DeltaFIFO::queueLength() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

std::size_t DeltaFIFO::totalDeltaCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t total = 0;
    for (const auto& entry : items_) {
        total += entry.second.size();
    }
    return total;
}

bool DeltaFIFO::hasPendingKey(const ObjectKey& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_.find(key) != items_.end();
}

std::vector<ObjectKey> DeltaFIFO::queueKeys() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::vector<ObjectKey>(queue_.begin(), queue_.end());
}

std::vector<Delta> DeltaFIFO::deltasForKey(const ObjectKey& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = items_.find(key);
    if (it == items_.end()) {
        return {};
    }
    return it->second;
}

bool DeltaFIFO::isClosed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return closed_;
}

} // namespace gsb::cp
