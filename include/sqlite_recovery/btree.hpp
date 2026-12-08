#pragma once

#include "sqlite_recovery/database.hpp"

#include <functional>
#include <span>
#include <string>
#include <vector>

namespace sqlite_recovery {

struct WalkOptions {
    bool decode_records = true;
    bool continue_after_cell_error = false;
    bool continue_after_page_error = false;
    std::uint32_t max_btree_depth = 0; // 0 uses the Database open option
    std::uint64_t max_btree_pages = 0; // 0 uses the Database open option
    DecodeOptions decode{};
};

struct WalkResult {
    BtreeStats stats;
    std::vector<Diagnostic> diagnostics;
};

using RecordVisitor = std::function<Status(const RecoveredRecord&)>;

// In-order traversal. A table walk yields table-leaf rows only; table
// interior keys are not rows. An index walk yields both interior and leaf
// index records. Every child page is validated and each page may be visited
// only once, so corrupt child links cannot cause an unbounded traversal.
[[nodiscard]] Result<WalkResult> walk_table(Database& database,
                                            std::uint32_t root_page,
                                            const RecordVisitor& visitor,
                                            const WalkOptions& options = {});

[[nodiscard]] Result<WalkResult> walk_index(Database& database,
                                            std::uint32_t root_page,
                                            const RecordVisitor& visitor,
                                            const WalkOptions& options = {});

struct SchemaEntry {
    std::string type;
    std::string name;
    std::string table_name;
    std::int64_t root_page = 0;
    std::string sql;
};

// Recover sqlite_schema (root page 1) without requiring the normal SQLite API.
[[nodiscard]] Result<std::vector<SchemaEntry>> read_schema(Database& database,
                                                           const WalkOptions& options = {});

} // namespace sqlite_recovery
