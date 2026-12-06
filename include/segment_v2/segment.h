// Segment V2 embedded indexing library — segment builder and scan orchestrator.
#pragma once

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

#include "segment_v2/ordinal_index.h"
#include "segment_v2/predicate.h"
#include "segment_v2/row_ranges.h"
#include "segment_v2/short_key_index.h"
#include "segment_v2/value.h"
#include "segment_v2/zone_map.h"

namespace segment_v2 {

struct ColumnSchema {
    DataType type = DataType::INT64;
    bool is_key = false;
};

struct SegmentOptions {
    uint32_t page_rows = 256;
    ShortKeyOptions short_key;
};

struct ScanStats {
    uint32_t total_rows = 0;
    uint32_t surviving_rows = 0;
    uint32_t short_key_candidate_rows = 0;
    uint32_t candidate_pages_after_zone = 0;  // distinct pages kept per filter col
    // Number of column pages decoded: filter columns first, projection columns
    // only for pages that contain at least one surviving row.
    uint32_t filter_pages_loaded = 0;
    uint32_t projection_pages_loaded = 0;
    bool segment_zone_pruned = false;
};

class Segment {
public:
    Segment(std::vector<ColumnSchema> schema,
            std::vector<std::vector<Value>> columns,
            std::unique_ptr<ShortKeyIndex> short_key,
            std::vector<ZoneMapIndex> zone_maps,
            OrdinalIndex ordinal,
            uint32_t page_rows);

    uint32_t num_rows() const noexcept { return num_rows_; }
    uint32_t num_columns() const noexcept {
        return static_cast<uint32_t>(schema_.size());
    }

    const std::vector<ColumnSchema>& schema() const noexcept { return schema_; }
    const ShortKeyIndex& short_key_index() const { return *short_key_; }
    const ZoneMapIndex& zone_map_index(uint32_t col) const {
        return zone_maps_.at(col);
    }
    const OrdinalIndex& ordinal_index() const noexcept { return ordinal_; }
    const Value& value_at(uint32_t row, uint32_t col) const {
        return columns_.at(col).at(row);
    }

    // Run a DNF filter. Returns the surviving row ids and fills stats.
    RowRanges scan(const DNF& filter, ScanStats& stats) const;

    // Late materialization: decode only projection-column pages intersecting
    // the surviving rows. Returns one row per surviving row id, in order.
    std::vector<std::vector<Value>> materialize(
        const RowRanges& survivors,
        const std::vector<uint32_t>& projection_columns,
        ScanStats& stats) const;

    // One-shot scan + materialization.
    std::vector<std::vector<Value>> scan_and_materialize(
        const DNF& filter,
        const std::vector<uint32_t>& projection_columns,
        ScanStats& stats) const;

    uint32_t page_of_row(uint32_t row) const {
        return row / page_rows_;
    }

    uint32_t num_pages() const {
        return ordinal_.num_pages();
    }

private:
    std::vector<ColumnSchema> schema_;
    std::vector<std::vector<Value>> columns_;
    std::unique_ptr<ShortKeyIndex> short_key_;
    std::vector<ZoneMapIndex> zone_maps_;
    OrdinalIndex ordinal_;
    uint32_t page_rows_ = 0;
    uint32_t num_rows_ = 0;
};

class SegmentBuilder {
public:
    SegmentBuilder(std::vector<ColumnSchema> schema, SegmentOptions options);

    // Append one row in ascending short-key order. Row width must match schema.
    void append_row(const std::vector<Value>& row);

    std::unique_ptr<Segment> build();

private:
    std::vector<ColumnSchema> schema_;
    SegmentOptions options_;
    std::vector<std::vector<Value>> columns_;
    std::vector<DataType> key_types_;
    uint32_t key_column_count_ = 0;
};

}  // namespace segment_v2
