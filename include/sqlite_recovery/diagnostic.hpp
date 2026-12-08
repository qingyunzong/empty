#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace sqlite_recovery {

// A stable, fine-grained error taxonomy. Every parser failure carries the
// physical page, in-page byte offset and (when applicable) cell index.
enum class ErrorCode : std::uint16_t {
    none = 0,

    io_error,
    short_read,
    file_too_small,
    invalid_database_header,
    invalid_page_size,
    invalid_reserved_size,
    page_out_of_range,
    truncated_page,

    invalid_page_type,
    invalid_page_header,
    cell_pointer_array_overflow,
    cell_pointer_out_of_range,
    cell_pointer_overlap,
    cell_extent_overflow,
    cell_overlap,
    cell_content_start_invalid,

    varint_truncated,
    varint_overflow,
    payload_too_large,
    payload_truncated,

    overflow_pointer_truncated,
    overflow_page_out_of_range,
    overflow_chain_truncated,
    overflow_chain_cycle,
    overflow_page_reused,
    too_many_overflow_pages,

    freeblock_out_of_range,
    freeblock_bad_size,
    freeblock_overlap,
    freeblock_cycle,
    freeblock_out_of_order,

    invalid_record_header,
    record_header_overflow,
    record_header_mismatch,
    record_too_many_fields,
    invalid_serial_type,
    record_field_overflow,
    record_payload_mismatch,
    record_truncated,

    invalid_interior_child,
    btree_page_cycle,
    btree_page_reused,
    btree_depth_exceeded,
    btree_page_limit,
    invalid_root_page,
    invalid_argument,
};

constexpr std::uint32_t kNoCell = 0xffffffffu;
constexpr std::uint32_t kNoPage = 0u;

struct Diagnostic {
    ErrorCode code = ErrorCode::none;

    // Physical file location. page is one-based; zero means "not applicable".
    std::uint64_t file_offset = 0;
    std::uint32_t page = 0;
    std::uint32_t page_offset = 0;
    std::uint32_t cell_index = kNoCell;

    // Related page or in-page offset (for example, the target of a bad link).
    std::uint64_t related = 0;
    std::uint32_t depth = 0;
    std::string detail;

    [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::none; }
    [[nodiscard]] explicit operator bool() const noexcept { return !ok(); }
    [[nodiscard]] std::string to_string() const;
};

[[nodiscard]] std::string_view error_code_name(ErrorCode code) noexcept;

struct Status {
    std::optional<Diagnostic> error;

    Status() = default;
    Status(Diagnostic diagnostic) : error(std::move(diagnostic)) {}

    [[nodiscard]] bool ok() const noexcept { return !error.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }
    [[nodiscard]] const Diagnostic& diagnostic() const noexcept {
        static const Diagnostic none{};
        return error ? *error : none;
    }
};

template <typename T>
class Result {
public:
    Result(T value) : value_(std::move(value)) {}
    Result(Diagnostic diagnostic) : error_(std::move(diagnostic)) {}

    [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    [[nodiscard]] T& value() & { return *value_; }
    [[nodiscard]] const T& value() const & { return *value_; }
    [[nodiscard]] T&& value() && { return std::move(*value_); }

    [[nodiscard]] const Diagnostic& diagnostic() const noexcept {
        static const Diagnostic none{};
        return error_ ? *error_ : none;
    }

private:
    std::optional<T> value_;
    std::optional<Diagnostic> error_;
};

inline Diagnostic make_diagnostic(ErrorCode code,
                                  std::uint32_t page,
                                  std::uint32_t page_offset,
                                  std::string detail = {},
                                  std::uint32_t cell_index = kNoCell) {
    Diagnostic d;
    d.code = code;
    d.page = page;
    d.page_offset = page_offset;
    d.cell_index = cell_index;
    d.detail = std::move(detail);
    return d;
}

} // namespace sqlite_recovery
