#include "segment_v2/segment.h"

#include <algorithm>
#include <set>
#include <utility>

namespace segment_v2 {

SegmentBuilder::SegmentBuilder(std::vector<ColumnSchema> schema,
                               SegmentOptions options)
    : schema_(std::move(schema)), options_(options) {
    if (schema_.empty()) {
        throw std::invalid_argument("segment schema must not be empty");
    }
    if (options_.page_rows == 0 || options_.short_key.block_rows == 0) {
        throw std::invalid_argument("page/block row counts must be non-zero");
    }
    columns_.resize(schema_.size());
    bool seen_non_key = false;
    for (const ColumnSchema& cs : schema_) {
        if (cs.is_key) {
            if (seen_non_key) {
                throw std::invalid_argument(
                    "key columns must form a prefix of the schema");
            }
            key_types_.push_back(cs.type);
        } else {
            seen_non_key = true;
        }
    }
    key_column_count_ = static_cast<uint32_t>(key_types_.size());
}

void SegmentBuilder::append_row(const std::vector<Value>& row) {
    if (row.size() != schema_.size()) {
        throw std::invalid_argument("row width does not match schema");
    }
    for (size_t c = 0; c < schema_.size(); ++c) {
        const Value& v = row[c];
        if (!value_is_null(v) && value_type(v) != schema_[c].type) {
            throw std::invalid_argument("value type does not match schema");
        }
        if (schema_[c].is_key && value_is_null(v)) {
            throw std::invalid_argument("key columns must not be NULL");
        }
    }

    for (size_t c = 0; c < schema_.size(); ++c) {
        columns_[c].push_back(row[c]);
    }
}

std::unique_ptr<Segment> SegmentBuilder::build() {
    uint32_t num_rows =
        columns_.empty() ? 0U
                         : static_cast<uint32_t>(columns_[0].size());
    auto short_key =
        std::make_unique<ShortKeyIndex>(key_types_, options_.short_key);

    OrdinalIndex ordinal;
    uint32_t num_pages =
        num_rows == 0 ? 0U : (num_rows - 1) / options_.page_rows + 1U;
    std::vector<std::vector<ZoneMap>> page_zones(schema_.size());
    for (uint32_t p = 0; p < num_pages; ++p) {
        uint32_t begin = p * options_.page_rows;
        uint32_t end = std::min(begin + options_.page_rows, num_rows);
        ordinal.append_page(static_cast<uint64_t>(p) * 4096U,
                            end - begin);
        for (size_t c = 0; c < schema_.size(); ++c) {
            ZoneMap zm;
            for (uint32_t r = begin; r < end; ++r) {
                zm.add_value(columns_[c][r]);
            }
            page_zones[c].push_back(std::move(zm));
        }
        // Sample the first row of the block containing this page.
        if (begin % options_.short_key.block_rows == 0) {
            std::vector<Value> key_row;
            for (uint32_t c = 0; c < key_column_count_; ++c) {
                key_row.push_back(columns_[c][begin]);
            }
            short_key->append_block_key(key_row);
        }
    }
    short_key->finish(num_rows);

    std::vector<ZoneMapIndex> zone_maps;
    zone_maps.reserve(schema_.size());
    for (size_t c = 0; c < schema_.size(); ++c) {
        zone_maps.emplace_back(static_cast<uint32_t>(c),
                               std::move(page_zones[c]));
    }

    return std::unique_ptr<Segment>(new Segment(
        std::move(schema_), std::move(columns_), std::move(short_key),
        std::move(zone_maps), std::move(ordinal), options_.page_rows));
}

Segment::Segment(std::vector<ColumnSchema> schema,
                 std::vector<std::vector<Value>> columns,
                 std::unique_ptr<ShortKeyIndex> short_key,
                 std::vector<ZoneMapIndex> zone_maps,
                 OrdinalIndex ordinal,
                 uint32_t page_rows)
    : schema_(std::move(schema)),
      columns_(std::move(columns)),
      short_key_(std::move(short_key)),
      zone_maps_(std::move(zone_maps)),
      ordinal_(std::move(ordinal)),
      page_rows_(page_rows),
      num_rows_(ordinal_.total_rows()) {}

namespace {

std::vector<uint32_t> filter_columns(const DNF& dnf) {
    std::set<uint32_t> cols;
    for (const Conjunction& conj : dnf) {
        for (const Predicate& pred : conj) {
            cols.insert(pred.column);
        }
    }
    return std::vector<uint32_t>(cols.begin(), cols.end());
}

}  // namespace

RowRanges Segment::scan(const DNF& filter, ScanStats& stats) const {
    stats = ScanStats{};
    stats.total_rows = num_rows_;
    if (num_rows_ == 0) {
        return RowRanges::none();
    }

    // 1. Segment-level zone map: whole-segment fast path.
    if (!filter.empty()) {
        if (ZoneMapIndex::can_prune_dnf_multi(zone_maps_, filter)) {
            stats.segment_zone_pruned = true;
            return RowRanges::none();
        }
    }

    // 2. Short-key candidate span.
    RowRanges candidates = short_key_->locate(filter);
    stats.short_key_candidate_rows =
        static_cast<uint32_t>(candidates.row_count());

    std::vector<uint32_t> fcols = filter_columns(filter);
    uint32_t page_count = num_pages();

    // 3. Page-level zone maps: a page is pruned when the DNF is prunable
    //    across the per-column zone maps (AND evidence inside each
    //    conjunction, OR across conjunctions).
    std::vector<bool> page_candidate(page_count, false);
    for (uint32_t p = 0; p < page_count; ++p) {
        bool pruned =
            ZoneMapIndex::page_can_prune_multi(zone_maps_, p, filter);
        page_candidate[p] = !pruned;
        if (!pruned) {
            ++stats.candidate_pages_after_zone;
        }
    }

    // 4. Decode filter-column pages only where zone maps could not prune.
    for (uint32_t p = 0; p < page_count; ++p) {
        if (page_candidate[p]) {
            stats.filter_pages_loaded +=
                static_cast<uint32_t>(fcols.size());
        }
    }

    // 5. Row-level DNF evaluation inside the short-key candidate rows, but
    //    only on pages surviving zone-map pruning.
    std::vector<uint32_t> survivor_rows;
    for (const RowRanges::Range& r : candidates.ranges()) {
        for (uint32_t row = r.begin; row < r.end; ++row) {
            uint32_t page = page_of_row(row);
            if (!page_candidate[page]) {
                continue;
            }
            std::vector<Value> row_view(schema_.size());
            for (uint32_t c : fcols) {
                row_view[c] = columns_[c][row];
            }
            if (eval_dnf(filter, row_view)) {
                survivor_rows.push_back(row);
            }
        }
    }

    std::vector<RowRanges::Range> survivor_ranges;
    for (size_t i = 0; i < survivor_rows.size(); ++i) {
        uint32_t begin = survivor_rows[i];
        uint32_t count = 1;
        while (i + 1 < survivor_rows.size() &&
               survivor_rows[i + 1] - survivor_rows[i] == 1) {
            ++i;
            ++count;
        }
        survivor_ranges.emplace_back(begin, begin + count);
    }
    RowRanges survivors(std::move(survivor_ranges));
    stats.surviving_rows = static_cast<uint32_t>(survivors.row_count());
    return survivors;
}

std::vector<std::vector<Value>> Segment::materialize(
    const RowRanges& survivors,
    const std::vector<uint32_t>& projection_columns,
    ScanStats& stats) const {
    for (uint32_t c : projection_columns) {
        if (c >= schema_.size()) {
            throw std::out_of_range("projection column out of range");
        }
    }
    std::vector<uint32_t> pages = ordinal_.pages_for_ranges(survivors);
    stats.projection_pages_loaded =
        static_cast<uint32_t>(pages.size()) *
        static_cast<uint32_t>(projection_columns.size());

    std::vector<std::vector<Value>> out;
    out.reserve(static_cast<size_t>(survivors.row_count()));
    for (uint32_t row : survivors.to_rows()) {
        std::vector<Value> projected;
        projected.reserve(projection_columns.size());
        for (uint32_t c : projection_columns) {
            projected.push_back(columns_[c][row]);
        }
        out.push_back(std::move(projected));
    }
    return out;
}

std::vector<std::vector<Value>> Segment::scan_and_materialize(
    const DNF& filter,
    const std::vector<uint32_t>& projection_columns,
    ScanStats& stats) const {
    RowRanges survivors = scan(filter, stats);
    return materialize(survivors, projection_columns, stats);
}

}  // namespace segment_v2
