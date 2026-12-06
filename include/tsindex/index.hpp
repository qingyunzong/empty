#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tsindex/matcher.hpp"
#include "tsindex/posting_list.hpp"
#include "tsindex/set_ops.hpp"
#include "tsindex/types.hpp"

namespace tsindex {

struct QueryResult {
    std::vector<Tsid> tsids;
    std::size_t candidate_count = 0;       // hits before tombstone filtering
    std::size_t tombstoned_filtered = 0;
    SetOpStats intersect_stats;
    std::vector<std::size_t> matcher_cardinalities;
};

struct IndexStats {
    std::size_t global_series = 0;
    std::size_t days = 0;
    std::size_t posting_lists = 0;
    std::size_t blocks = 0;
    std::size_t raw_bytes = 0;
    std::size_t compressed_bytes = 0;
    std::size_t tombstones = 0;

    double compression_ratio() const {
        if (compressed_bytes == 0) {
            return 1.0;
        }
        return static_cast<double>(raw_bytes) /
               static_cast<double>(compressed_bytes);
    }
};

// One calendar-day shard. It owns the active TSID set for the day, the
// per-label-name and per-(name,value) inverted postings, and the day-wide
// posting list used as the universe for missing-label / negation semantics.
struct DayData {
    DayId day = 0;
    bool dirty = true;

    std::unordered_set<Tsid> active;

    // Pre-compression builders retained so a late write can re-seal.
    std::vector<Tsid> all_builder;
    std::unordered_map<std::string, std::vector<Tsid>> name_builders;
    std::unordered_map<std::string,
                       std::unordered_map<std::string, std::vector<Tsid>>>
        value_builders;

    PostingList all_postings;
    std::unordered_map<std::string, PostingList> name_postings;
    std::unordered_map<std::string,
                       std::unordered_map<std::string, PostingList>>
        value_postings;
};

// Embeddable time-series inverted label index with per-day sharding.
//
// Identity model:
//   * A normalized LabelSet maps to one process-global monotonic TSID.
//     The same label set written on different days reuses that TSID.
//   * Each day only registers the TSIDs actually active on that day, so a
//     query against day D never sees series whose only activity is on other
//     days (no historical-zombie pollution).
//   * Re-adding the same LabelSet to the same day is idempotent and returns
//     the same TSID.
class TimeSeriesIndex {
public:
    TimeSeriesIndex() = default;

    // Register a canonical label set for the given day. Returns the global
    // monotonic TSID (stable across days and repeated calls).
    Tsid AddSeries(DayId day, LabelSet labels) {
        const LabelSet canonical = std::move(labels);
        Tsid tsid = kInvalidTsid;
        auto registry_it = registry_.find(canonical);
        if (registry_it != registry_.end()) {
            tsid = registry_it->second;
        } else {
            tsid = next_tsid_++;
            if (tsid == kInvalidTsid) {
                throw std::overflow_error("tsindex: TSID space exhausted");
            }
            registry_.emplace(canonical, tsid);
            labels_by_tsid_.emplace(tsid, canonical);
        }

        DayData& data = days_[day];
        data.day = day;
        data.dirty = true;
        data.active.insert(tsid);
        data.all_builder.push_back(tsid);
        for (const Label& label : canonical.labels()) {
            data.name_builders[label.name].push_back(tsid);
            data.value_builders[label.name][label.value].push_back(tsid);
        }
        return tsid;
    }

    Tsid AddSeries(DayId day,
                   std::initializer_list<std::pair<std::string, std::string>>
                       pairs) {
        std::vector<Label> labels;
        labels.reserve(pairs.size());
        for (const auto& pair : pairs) {
            labels.push_back(Label{pair.first, pair.second});
        }
        return AddSeries(day, LabelSet(std::move(labels)));
    }

    // Compress all dirty day shards. Query() seals automatically; call this
    // explicitly when you want compression statistics after writes.
    void Seal() {
        for (auto& entry : days_) {
            SealDay(entry.second);
        }
    }

    void MarkTombstone(Tsid tsid) { tombstones_.insert(tsid); }

    bool IsTombstoned(Tsid tsid) const {
        return tombstones_.find(tsid) != tombstones_.end();
    }

    std::size_t TombstoneCount() const noexcept { return tombstones_.size(); }

    const LabelSet* LabelsOf(Tsid tsid) const {
        auto it = labels_by_tsid_.find(tsid);
        return it == labels_by_tsid_.end() ? nullptr : &it->second;
    }

    std::size_t GlobalSeriesCount() const noexcept {
        return registry_.size();
    }

    std::size_t DaySeriesCount(DayId day) const {
        auto it = days_.find(day);
        return it == days_.end() ? 0U : it->second.active.size();
    }

    bool HasDay(DayId day) const { return days_.find(day) != days_.end(); }

    std::vector<DayId> Days() const {
        std::vector<DayId> result;
        result.reserve(days_.size());
        for (const auto& entry : days_) {
            result.push_back(entry.first);
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    // Direct access to a sealed value posting (for tests / embedding).
    const PostingList* GetPosting(DayId day, std::string_view name,
                                  std::string_view value) const {
        auto day_it = days_.find(day);
        if (day_it == days_.end()) {
            return nullptr;
        }
        const DayData& data = day_it->second;
        auto name_it = data.value_postings.find(std::string(name));
        if (name_it == data.value_postings.end()) {
            return nullptr;
        }
        auto value_it = name_it->second.find(std::string(value));
        if (value_it == name_it->second.end()) {
            return nullptr;
        }
        return &value_it->second;
    }

    QueryResult Query(DayId day, const Selector& selector) {
        EnsureSealed();
        QueryResult result;
        auto day_it = days_.find(day);
        if (day_it == days_.end()) {
            return result;
        }
        DayData& data = day_it->second;

        QueryPlan plan;
        std::vector<const PostingList*> candidates;
        candidates.reserve(selector.matchers().size() + 1U);
        for (const Matcher& matcher : selector.matchers()) {
            const PostingList* candidate = BuildCandidate(data, matcher, plan);
            candidates.push_back(candidate);
            result.matcher_cardinalities.push_back(candidate->size());
        }
        if (candidates.empty()) {
            candidates.push_back(&data.all_postings);
            result.matcher_cardinalities.push_back(data.all_postings.size());
        }

        const std::vector<Tsid> hits =
            MultiIntersect(std::move(candidates), &result.intersect_stats);
        result.candidate_count = hits.size();
        for (Tsid tsid : hits) {
            if (tombstones_.find(tsid) != tombstones_.end()) {
                ++result.tombstoned_filtered;
                continue;
            }
            result.tsids.push_back(tsid);
        }
        return result;
    }

    QueryResult Query(DayId day, std::string_view selector_text) {
        return Query(day, Selector::Parse(selector_text));
    }

    // Brute-force oracle: scan every active series of the day and evaluate the
    // selector directly against its normalized labels. Used by tests to prove
    // index/query equivalence.
    std::vector<Tsid> BruteForceQuery(DayId day, const Selector& selector) const {
        std::vector<Tsid> result;
        auto day_it = days_.find(day);
        if (day_it == days_.end()) {
            return result;
        }
        for (Tsid tsid : day_it->second.active) {
            const LabelSet* labels = LabelsOf(tsid);
            if (labels != nullptr && selector.Matches(*labels)) {
                result.push_back(tsid);
            }
        }
        std::sort(result.begin(), result.end());
        result.erase(std::unique(result.begin(), result.end()), result.end());
        return result;
    }

    IndexStats GetStats() const {
        IndexStats stats;
        stats.global_series = registry_.size();
        stats.days = days_.size();
        stats.tombstones = tombstones_.size();
        for (const auto& day_entry : days_) {
            const DayData& data = day_entry.second;
            AddListStats(data.all_postings, stats);
            for (const auto& name_entry : data.name_postings) {
                AddListStats(name_entry.second, stats);
            }
            for (const auto& name_entry : data.value_postings) {
                for (const auto& value_entry : name_entry.second) {
                    AddListStats(value_entry.second, stats);
                }
            }
        }
        return stats;
    }

private:
    struct QueryPlan {
        std::vector<std::unique_ptr<PostingList>> owned;

        const PostingList* Own(PostingList list) {
            owned.push_back(std::make_unique<PostingList>(std::move(list)));
            return owned.back().get();
        }
    };

    static void AddListStats(const PostingList& list, IndexStats& stats) {
        if (list.empty()) {
            return;
        }
        ++stats.posting_lists;
        stats.blocks += list.block_count();
        stats.raw_bytes += list.raw_bytes();
        stats.compressed_bytes += list.compressed_bytes();
    }

    void EnsureSealed() {
        for (auto& entry : days_) {
            if (entry.second.dirty) {
                SealDay(entry.second);
            }
        }
    }

    static void SortUnique(std::vector<Tsid>& values) {
        std::sort(values.begin(), values.end());
        values.erase(std::unique(values.begin(), values.end()), values.end());
    }

    void SealDay(DayData& data) {
        SortUnique(data.all_builder);
        data.all_postings = PostingList(data.all_builder);

        for (auto& entry : data.name_builders) {
            SortUnique(entry.second);
            data.name_postings.emplace(entry.first, PostingList(entry.second));
        }
        for (auto& name_entry : data.value_builders) {
            std::unordered_map<std::string, PostingList>& target =
                data.value_postings[name_entry.first];
            for (auto& value_entry : name_entry.second) {
                SortUnique(value_entry.second);
                target.emplace(value_entry.first, PostingList(value_entry.second));
            }
        }
        data.dirty = false;
    }

    // Candidate posting for the exact semantics of name=value, including the
    // foo="" rule (explicit empty values unioned with series missing foo).
    const PostingList* EqualityCandidate(DayData& data,
                                          const std::string& name,
                                          const std::string& value,
                                          QueryPlan& plan) {
        auto name_value_it = data.value_postings.find(name);
        if (!value.empty()) {
            if (name_value_it != data.value_postings.end()) {
                auto value_it = name_value_it->second.find(value);
                if (value_it != name_value_it->second.end()) {
                    return &value_it->second;
                }
            }
            return &EmptyPostingList();
        }

        // name == ""  <=>  Labels.Get(name) == ""
        auto name_all_it = data.name_postings.find(name);
        if (name_all_it == data.name_postings.end()) {
            // No series carries this label at all: every active series has
            // the implicit empty value.
            return &data.all_postings;
        }
        const PostingList& name_all = name_all_it->second;
        PostingList missing(
            DifferencePostingLists(data.all_postings, name_all));
        if (name_value_it == data.value_postings.end()) {
            return plan.Own(std::move(missing));
        }
        auto empty_it = name_value_it->second.find(std::string{});
        if (empty_it == name_value_it->second.end()) {
            return plan.Own(std::move(missing));
        }
        PostingList equality_empty(
            UnionPostingLists(empty_it->second, missing));
        return plan.Own(std::move(equality_empty));
    }

    const PostingList* RegexCandidate(DayData& data, const Matcher& matcher,
                                      QueryPlan& plan) {
        const MiniRegex& regex = matcher.Regex();
        auto name_value_it = data.value_postings.find(matcher.name());
        if (name_value_it == data.value_postings.end()) {
            // The label is absent on every series; only the implicit "" can
            // match.
            return regex.Matches(std::string_view{}) ? &data.all_postings
                                                      : &EmptyPostingList();
        }

        std::vector<const PostingList*> parts;
        const bool empty_matches = regex.Matches(std::string_view{});
        for (const auto& value_entry : name_value_it->second) {
            if (value_entry.first.empty()) {
                continue;  // handled together with missing-label semantics
            }
            if (regex.Matches(value_entry.first)) {
                parts.push_back(&value_entry.second);
            }
        }
        if (empty_matches) {
            parts.push_back(
                EqualityCandidate(data, matcher.name(), std::string{}, plan));
        }
        if (parts.empty()) {
            return &EmptyPostingList();
        }
        if (parts.size() == 1U) {
            return parts.front();
        }
        return plan.Own(PostingList(MultiUnion(parts)));
    }

    const PostingList* BuildCandidate(DayData& data, const Matcher& matcher,
                                     QueryPlan& plan) {
        switch (matcher.op()) {
            case MatchOp::Equal:
                return EqualityCandidate(data, matcher.name(),
                                        matcher.operand(), plan);
            case MatchOp::NotEqual: {
                const PostingList* equal = EqualityCandidate(
                    data, matcher.name(), matcher.operand(), plan);
                return plan.Own(
                    PostingList(
                        DifferencePostingLists(data.all_postings, *equal)));
            }
            case MatchOp::RegexMatch:
                return RegexCandidate(data, matcher, plan);
            case MatchOp::RegexNotMatch: {
                const PostingList* matched = RegexCandidate(data, matcher, plan);
                return plan.Own(
                    PostingList(
                        DifferencePostingLists(data.all_postings, *matched)));
            }
        }
        return &EmptyPostingList();
    }

    std::uint64_t next_tsid_ = 1;
    std::unordered_map<LabelSet, Tsid, LabelSetHash, LabelSetEqual> registry_;
    std::unordered_map<Tsid, LabelSet> labels_by_tsid_;
    std::unordered_map<DayId, DayData> days_;
    std::unordered_set<Tsid> tombstones_;
};

}  // namespace tsindex
