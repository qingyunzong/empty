#include "sqlite_recovery/btree.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <utility>
#include <variant>

namespace sqlite_recovery {

namespace {

enum class WalkKind {
    table,
    index,
};

class Walker {
public:
    Walker(Database& database,
           WalkKind kind,
           const RecordVisitor& visitor,
           const WalkOptions& options)
        : database_(database), kind_(kind), visitor_(visitor), options_(options) {
        if (options_.max_btree_depth == 0u) {
            options_.max_btree_depth = database_.options().max_btree_depth;
        }
        if (options_.max_btree_pages == 0u) {
            options_.max_btree_pages = database_.options().max_btree_pages;
        }
    }

    Result<WalkResult> run(std::uint32_t root_page) {
        if (root_page == 0u || root_page > database_.page_count()) {
            Diagnostic diagnostic =
                make_diagnostic(ErrorCode::invalid_root_page, root_page, 0,
                                "root page is outside the physical database");
            diagnostic.file_offset = database_.file_offset(root_page);
            return diagnostic;
        }

        auto root = database_.btree_page(root_page);
        if (!root) {
            if (options_.continue_after_page_error) {
                result_.diagnostics.push_back(root.diagnostic());
                return std::move(result_);
            }
            return root.diagnostic();
        }
        if ((kind_ == WalkKind::table && !root.value().is_table_page()) ||
            (kind_ == WalkKind::index && !root.value().is_index_page())) {
            Diagnostic diagnostic =
                make_diagnostic(ErrorCode::invalid_root_page, root_page,
                                root.value().header_offset,
                                kind_ == WalkKind::table
                                    ? "root page is not a table B-tree"
                                    : "root page is not an index B-tree");
            diagnostic.file_offset =
                database_.file_offset(root_page, root.value().header_offset);
            return diagnostic;
        }

        visited_.insert(root_page);
        active_.insert(root_page);
        const Status status = visit_page(std::move(root).value(), 0u, root_page);
        active_.erase(root_page);
        if (!status.ok()) {
            return status.diagnostic();
        }
        return std::move(result_);
    }

private:
    bool remember_error(const Diagnostic& diagnostic, bool page_error) {
        result_.diagnostics.push_back(diagnostic);
        return page_error ? options_.continue_after_page_error
                          : options_.continue_after_cell_error;
    }

    Status child_error(std::uint32_t parent_page,
                       std::uint32_t cell_offset,
                       std::uint32_t cell_index,
                       std::uint32_t child_page,
                       ErrorCode code,
                       std::string detail,
                       bool page_error) {
        Diagnostic diagnostic = make_diagnostic(code, parent_page, cell_offset,
                                                 std::move(detail), cell_index);
        diagnostic.file_offset = database_.file_offset(parent_page, cell_offset);
        diagnostic.related = child_page;
        if (remember_error(diagnostic, page_error)) {
            return {};
        }
        return diagnostic;
    }

    Status visit_child(std::uint32_t child_page,
                       std::uint32_t depth,
                       std::uint32_t parent_page,
                       std::uint32_t cell_offset,
                       std::uint32_t cell_index) {
        if (child_page == 0u || child_page > database_.page_count()) {
            return child_error(parent_page, cell_offset, cell_index, child_page,
                               ErrorCode::invalid_interior_child,
                               "child page " + std::to_string(child_page) +
                                   " is outside the physical database",
                               false);
        }
        if (active_.count(child_page) != 0u) {
            return child_error(parent_page, cell_offset, cell_index, child_page,
                               ErrorCode::btree_page_cycle,
                               "child page " + std::to_string(child_page) +
                                   " points back to an ancestor",
                               true);
        }
        if (visited_.count(child_page) != 0u) {
            return child_error(parent_page, cell_offset, cell_index, child_page,
                               ErrorCode::btree_page_reused,
                               "child page " + std::to_string(child_page) +
                                   " was already visited",
                               true);
        }
        if (depth >= options_.max_btree_depth) {
            return child_error(parent_page, cell_offset, cell_index, child_page,
                               ErrorCode::btree_depth_exceeded,
                               "B-tree depth exceeds configured maximum " +
                                   std::to_string(options_.max_btree_depth),
                               true);
        }
        if (result_.stats.pages_visited >= options_.max_btree_pages) {
            return child_error(parent_page, cell_offset, cell_index, child_page,
                               ErrorCode::btree_page_limit,
                               "B-tree page limit reached", true);
        }

        auto child = database_.btree_page(child_page);
        if (!child) {
            if (remember_error(child.diagnostic(), true)) {
                return {};
            }
            return child.diagnostic();
        }
        const bool type_ok = kind_ == WalkKind::table
                                 ? child.value().is_table_page()
                                 : child.value().is_index_page();
        if (!type_ok) {
            return child_error(parent_page, cell_offset, cell_index, child_page,
                               ErrorCode::invalid_interior_child,
                               "child page has the wrong B-tree type", false);
        }

        visited_.insert(child_page);
        active_.insert(child_page);
        const Status status = visit_page(std::move(child).value(), depth, child_page);
        active_.erase(child_page);
        return status;
    }

    Status visit_page(const BtreePage& page, std::uint32_t depth, std::uint32_t page_number) {
        ++result_.stats.pages_visited;
        result_.stats.max_depth = std::max(result_.stats.max_depth, depth + 1u);
        if (page.is_leaf()) {
            ++result_.stats.leaf_pages;
        } else {
            ++result_.stats.interior_pages;
        }

        const bool is_table_page = page.is_table_page();
        const bool is_leaf = page.is_leaf();

        for (std::uint32_t i = 0; i < page.cell_count; ++i) {
            const std::uint16_t cell_index = static_cast<std::uint16_t>(i);
            auto cell = database_.cell(page, cell_index);
            if (!cell) {
                if (remember_error(cell.diagnostic(), false)) {
                    continue;
                }
                return cell.diagnostic();
            }
            ++result_.stats.cells_visited;

            if (!is_leaf) {
                if (!cell.value().has_left_child) {
                    Diagnostic diagnostic =
                        make_diagnostic(ErrorCode::invalid_interior_child, page_number,
                                        cell.value().offset, "interior cell has no child",
                                        cell_index);
                    diagnostic.file_offset =
                        database_.file_offset(page_number, cell.value().offset);
                    if (!remember_error(diagnostic, false)) {
                        return diagnostic;
                    }
                    continue;
                }
                const Status status = visit_child(cell.value().left_child, depth + 1u,
                                                  page_number, cell.value().offset,
                                                  cell_index);
                if (!status.ok()) {
                    return status;
                }
            }

            const bool yields_record =
                (is_table_page && is_leaf) || (!is_table_page);
            if (!yields_record || !options_.decode_records) {
                continue;
            }

            auto record = database_.record(cell.value(), options_.decode);
            if (!record) {
                if (remember_error(record.diagnostic(), false)) {
                    continue;
                }
                return record.diagnostic();
            }
            ++result_.stats.records_recovered;
            if (visitor_) {
                Status status = visitor_(record.value());
                if (!status.ok()) {
                    Diagnostic diagnostic = status.diagnostic();
                    if (diagnostic.page == 0u) {
                        diagnostic.page = page_number;
                    }
                    if (diagnostic.file_offset == 0u) {
                        diagnostic.file_offset =
                            database_.file_offset(page_number, cell.value().offset);
                    }
                    return diagnostic;
                }
            }
        }

        if (!is_leaf) {
            const Status status = visit_child(page.right_child, depth + 1u, page_number,
                                              page.header_offset + 8u, kNoCell);
            if (!status.ok()) {
                return status;
            }
        }
        return {};
    }

    Database& database_;
    WalkKind kind_;
    const RecordVisitor& visitor_;
    WalkOptions options_;
    WalkResult result_;
    std::unordered_set<std::uint32_t> visited_;
    std::unordered_set<std::uint32_t> active_;
};

std::string string_field(const SerialField& field) {
    if (const auto* text = std::get_if<std::string>(&field.value)) {
        return *text;
    }
    return {};
}

bool integer_field(const SerialField& field, std::int64_t& value) {
    if (const auto* integer = std::get_if<std::int64_t>(&field.value)) {
        value = *integer;
        return true;
    }
    return false;
}

} // namespace

Result<WalkResult> walk_table(Database& database,
                              std::uint32_t root_page,
                              const RecordVisitor& visitor,
                              const WalkOptions& options) {
    Walker walker(database, WalkKind::table, visitor, options);
    return walker.run(root_page);
}

Result<WalkResult> walk_index(Database& database,
                              std::uint32_t root_page,
                              const RecordVisitor& visitor,
                              const WalkOptions& options) {
    Walker walker(database, WalkKind::index, visitor, options);
    return walker.run(root_page);
}

Result<std::vector<SchemaEntry>> read_schema(Database& database,
                                             const WalkOptions& options) {
    WalkOptions effective = options;
    effective.decode_records = true;

    std::vector<SchemaEntry> entries;
    auto walk = walk_table(
        database, 1u,
        [&](const RecoveredRecord& record) -> Status {
            const Record& decoded = record.record;
            if (decoded.fields.size() < 5u) {
                Diagnostic diagnostic =
                    make_diagnostic(ErrorCode::invalid_record_header, record.page, 0,
                                    "sqlite_schema record has fewer than five columns");
                diagnostic.cell_index = record.cell_index;
                diagnostic.file_offset =
                    database.file_offset(record.page);
                return diagnostic;
            }

            SchemaEntry entry;
            entry.type = string_field(decoded.fields[0]);
            entry.name = string_field(decoded.fields[1]);
            entry.table_name = string_field(decoded.fields[2]);
            if (!integer_field(decoded.fields[3], entry.root_page)) {
                Diagnostic diagnostic =
                    make_diagnostic(ErrorCode::invalid_record_header, record.page, 0,
                                    "sqlite_schema rootpage is not an integer");
                diagnostic.cell_index = record.cell_index;
                return diagnostic;
            }
            entry.sql = string_field(decoded.fields[4]);
            if (entry.root_page < 0 ||
                (entry.root_page > 0 &&
                 static_cast<std::uint64_t>(entry.root_page) > database.page_count())) {
                Diagnostic diagnostic =
                    make_diagnostic(ErrorCode::invalid_root_page, record.page, 0,
                                    "sqlite_schema rootpage is outside the physical database");
                diagnostic.cell_index = record.cell_index;
                diagnostic.related = static_cast<std::uint64_t>(entry.root_page);
                return diagnostic;
            }
            entries.push_back(std::move(entry));
            return {};
        },
        effective);
    if (!walk) {
        return walk.diagnostic();
    }
    return entries;
}

} // namespace sqlite_recovery
