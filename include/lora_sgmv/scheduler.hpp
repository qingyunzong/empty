#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

#include "lora_sgmv/types.hpp"

namespace lora_sgmv {

struct SchedulerRequest {
    std::uint64_t request_id = 0;
    AdapterId adapter = kNoAdapter;  // kNoAdapter => LoRA-disabled passthrough
    std::uint64_t enqueue_tick = 0;  // logical arrival time
};

struct SubBatch {
    std::vector<std::uint64_t> request_ids;
    std::vector<AdapterId> unique_adapters;  // adapters the pool must pin
    int max_rank = 0;
};

struct SchedulerConfig {
    // Residency capacity available to one sub-batch, keyed by LoRA rank.
    std::unordered_map<int, int> slots_per_rank;
    // Hard cap on the number of requests in one sub-batch.
    int max_batch_size = 32;
    // Maximum number of sub-batches emitted per scheduling round. Requests
    // left over stay queued for the next round (0 means unlimited).
    int max_sub_batches_per_round = 0;
    // Starvation guard: once the oldest request of an adapter has waited this
    // many ticks, that adapter is forced to the front of the selection. A
    // value of 0 disables the guard.
    std::uint64_t max_wait_guarantee = 0;
    // Priority = batch_size * reuse_weight + aging_weight * wait_time.
    float reuse_weight = 1.0f;
    float aging_weight = 1.0f;
};

struct SchedulerStats {
    std::uint64_t sub_batches_emitted = 0;
    std::uint64_t max_wait_observed = 0;
};

// Conflict-aware batch packer. Requests referencing adapters that cannot be
// co-resident are split into capacity-feasible sub-batches, requests are
// clustered by adapter id for weight reuse, and waiting-time aging prevents
// cold small tenants from starving behind a hot tenant.
class BatchScheduler {
public:
    explicit BatchScheduler(SchedulerConfig config)
        : config_(std::move(config)) {}

    // Packs one scheduling round at logical time `now`. If
    // max_sub_batches_per_round is exceeded, unscheduled requests remain in
    // `queue` for the next round; otherwise the queue is fully consumed.
    std::vector<SubBatch> schedule(std::vector<SchedulerRequest>& queue,
                                   std::uint64_t now) {
        std::vector<SubBatch> result;
        if (queue.empty()) {
            return result;
        }

        struct Entry {
            std::uint64_t request_id;
            AdapterId adapter;
            std::uint64_t enqueue_tick;
            bool scheduled = false;
        };
        std::vector<Entry> entries;
        entries.reserve(queue.size());
        for (const SchedulerRequest& req : queue) {
            entries.push_back(
                Entry{req.request_id, req.adapter, req.enqueue_tick, false});
        }

        std::unordered_map<AdapterId, std::vector<std::size_t>> by_adapter;
        std::vector<std::size_t> passthrough;
        by_adapter.reserve(entries.size());
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].adapter == kNoAdapter) {
                passthrough.push_back(i);
            } else {
                by_adapter[entries[i].adapter].push_back(i);
            }
        }

        std::unordered_map<AdapterId, std::uint64_t> oldest_tick;
        oldest_tick.reserve(by_adapter.size());
        for (const auto& kv : by_adapter) {
            std::uint64_t oldest = std::numeric_limits<std::uint64_t>::max();
            for (const std::size_t idx : kv.second) {
                oldest = std::min(oldest, entries[idx].enqueue_tick);
            }
            oldest_tick.emplace(kv.first, oldest);
        }

        std::unordered_map<int, int> slots_left = config_.slots_per_rank;
        std::unordered_map<AdapterId, char> selected;
        int room = config_.max_batch_size;
        SubBatch current;

        auto round_budget_reached = [&]() {
            return config_.max_sub_batches_per_round > 0 &&
                   static_cast<int>(result.size()) >=
                       config_.max_sub_batches_per_round;
        };

        auto commit = [&]() {
            if (current.request_ids.empty()) {
                return false;
            }
            std::sort(current.unique_adapters.begin(),
                      current.unique_adapters.end());
            for (const std::uint64_t request_id : current.request_ids) {
                for (Entry& entry : entries) {
                    if (entry.request_id == request_id) {
                        entry.scheduled = true;
                        stats_.max_wait_observed = std::max(
                            stats_.max_wait_observed,
                            now - entry.enqueue_tick);
                        break;
                    }
                }
            }
            result.push_back(std::move(current));
            current = SubBatch{};
            slots_left = config_.slots_per_rank;
            selected.clear();
            room = config_.max_batch_size;
            return true;
        };

        // Emit the open batch unless the round budget is exhausted. When the
        // budget is full the batch stays open (its entries remain unscheduled
        // and are returned to the queue for the next round).
        auto flush = [&]() -> bool {
            if (round_budget_reached()) {
                return false;
            }
            return commit();
        };

        while (!by_adapter.empty()) {
            // Open a fresh sub-batch whenever the previous one filled up.
            if (room <= 0) {
                if (!flush()) {
                    break;
                }
            }
            // The round budget is consumed only by fully emitted batches.
            if (round_budget_reached()) {
                break;
            }

            AdapterId forced = kNoAdapter;
            if (config_.max_wait_guarantee > 0) {
                for (const auto& kv : by_adapter) {
                    const AdapterId id = kv.first;
                    if (selected.find(id) != selected.end()) {
                        continue;
                    }
                    const int rank = rankOf(id);
                    const auto cap = slots_left.find(rank);
                    if (cap == slots_left.end() || cap->second <= 0) {
                        continue;
                    }
                    if (static_cast<int>(kv.second.size()) > room) {
                        continue;
                    }
                    const std::uint64_t wait = now - oldest_tick[id];
                    if (wait >= config_.max_wait_guarantee) {
                        forced = id;  // aging guard: oldest waiting tenant wins
                        break;
                    }
                }
            }

            AdapterId best = kNoAdapter;
            float best_score = 0.0f;
            int best_rank = 0;
            for (const auto& kv : by_adapter) {
                const AdapterId id = kv.first;
                if (selected.find(id) != selected.end()) {
                    continue;
                }
                const int rank = rankOf(id);
                const auto cap = slots_left.find(rank);
                if (cap == slots_left.end() || cap->second <= 0) {
                    continue;  // cannot fit into the current sub-batch
                }
                const std::size_t group_size = kv.second.size();
                if (static_cast<int>(group_size) > room) {
                    continue;  // grouping keeps an adapter wholly in one batch
                }
                if (forced != kNoAdapter && id != forced) {
                    continue;
                }
                const std::uint64_t wait = now - oldest_tick[id];
                const float score =
                    config_.reuse_weight *
                        static_cast<float>(group_size) +
                    config_.aging_weight * static_cast<float>(wait);
                if (best == kNoAdapter || score > best_score) {
                    best = id;
                    best_score = score;
                    best_rank = rank;
                }
            }

            if (best == kNoAdapter) {
                // Nothing fits the open batch; if it already holds work,
                // emit it and retry, otherwise stop to avoid a busy loop.
                if (!current.request_ids.empty()) {
                    if (!flush()) {
                        break;
                    }
                    continue;
                }
                break;
            }

            auto indices = by_adapter[best];
            current.unique_adapters.push_back(best);
            current.max_rank = std::max(current.max_rank, best_rank);
            for (const std::size_t idx : indices) {
                current.request_ids.push_back(entries[idx].request_id);
            }
            room -= static_cast<int>(indices.size());
            --slots_left[best_rank];
            selected.emplace(best, 0);
            by_adapter.erase(best);

            // Each adapter group closes its own sub-batch in the common
            // single-slot configuration; emit now and honor the round budget.
            if (slots_left[best_rank] <= 0) {
                if (!flush()) {
                    break;
                }
                if (round_budget_reached()) {
                    break;
                }
            }
        }

        // LoRA-disabled requests only consume request slots, never device slots.
        // They are therefore allowed to travel with an open adapter batch or
        // form their own batches without consuming the adapter-batch budget.
        for (const std::size_t idx : passthrough) {
            if (room <= 0) {
                if (round_budget_reached()) {
                    commit();  // passthrough-only batch: bypass adapter budget
                } else {
                    flush();
                }
            }
            current.request_ids.push_back(entries[idx].request_id);
            --room;
        }
        if (round_budget_reached()) {
            commit();  // passthrough-only batch: bypass adapter budget
        } else {
            flush();
        }

        stats_.sub_batches_emitted +=
            static_cast<std::uint64_t>(result.size());

        // Rebuild the queue from entries that were not scheduled this round.
        std::vector<SchedulerRequest> remaining;
        remaining.reserve(entries.size());
        for (const Entry& entry : entries) {
            if (!entry.scheduled) {
                remaining.push_back(SchedulerRequest{
                    entry.request_id, entry.adapter, entry.enqueue_tick});
            }
        }
        queue.swap(remaining);
        return result;
    }

    // Registers the rank of an adapter so the scheduler can size sub-batches.
    void registerAdapter(AdapterId id, int rank) {
        adapter_rank_[id] = rank;
    }

    const SchedulerStats& stats() const { return stats_; }
    const SchedulerConfig& config() const { return config_; }

private:
    int rankOf(AdapterId id) const {
        const auto it = adapter_rank_.find(id);
        return it == adapter_rank_.end() ? 0 : it->second;
    }

    SchedulerConfig config_;
    SchedulerStats stats_;
    std::unordered_map<AdapterId, int> adapter_rank_;
};

}  // namespace lora_sgmv
