#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace lineflow {

inline constexpr uint32_t kFormatVersion = 1;
inline constexpr uint8_t kMagic0 = static_cast<uint8_t>('L');
inline constexpr uint8_t kMagic1 = static_cast<uint8_t>('F');
inline constexpr uint8_t kMagic2 = static_cast<uint8_t>('L');
inline constexpr uint8_t kMagic3 = static_cast<uint8_t>('1');
inline constexpr uint8_t kHeaderSize = 16;
inline constexpr uint8_t kOpcodeBase = 13;

inline constexpr uint64_t kDefaultMaxSteps = 2'000'000;
inline constexpr uint64_t kDefaultMaxMemoryBytes = 256ULL * 1024ULL * 1024ULL;
inline constexpr uint64_t kMaxProtocolPendingBytes = 512;
inline constexpr uint64_t kMaxExtendedPayloadBytes = 256;
inline constexpr int64_t kMaxRepresentableLine = 0xffff'ffffLL;

enum class ErrorCode : uint8_t {
    Ok = 0,
    InvalidArgument,
    InvalidMagic,
    UnsupportedVersion,
    InvalidHeader,
    TruncatedInput,
    MalformedLeb128,
    IntegerOverflow,
    InvalidOpcode,
    InvalidExtendedOpcode,
    ExtendedLength,
    InvalidInstruction,
    StepQuotaExceeded,
    MemoryQuotaExceeded,
    PendingQuotaExceeded,
    MissingTerminator,
    TrailingInput,
    SinkFailure,
    StreamFinished,
};

const char* error_code_name(ErrorCode code) noexcept;

struct DecodeLimits {
    uint64_t max_steps = kDefaultMaxSteps;
    uint64_t max_memory_bytes = kDefaultMaxMemoryBytes;
};

struct DecodeOptions {
    DecodeLimits limits{};
    bool require_terminator = true;
    bool validate_line_domain = true;
};

enum RowFlag : uint32_t {
    RowNone = 0U,
    RowIsStatement = 1U << 0,
    RowBasicBlock = 1U << 1,
    RowEndSequence = 1U << 2,
    RowPrologueEnd = 1U << 3,
    RowEpilogueBegin = 1U << 4,
};

struct LineRow {
    uint64_t address = 0;
    int64_t line = 0;
    uint32_t file = 1;
    uint32_t column = 0;
    uint32_t flags = RowNone;
};

struct DecodeReport {
    ErrorCode code = ErrorCode::Ok;
    std::string message;
    uint64_t bytes_consumed = 0;
    uint64_t steps = 0;
    uint64_t rows = 0;
    uint64_t end_sequences = 0;
    bool end_seen = false;

    [[nodiscard]] bool ok() const noexcept { return code == ErrorCode::Ok; }
    explicit operator bool() const noexcept { return ok(); }
};

class LineSink {
public:
    virtual ~LineSink() = default;

    [[nodiscard]] virtual bool on_row(const LineRow& row) = 0;
    virtual void on_end_sequence(uint64_t sequence_index, const LineRow& terminal_state) {
        (void)sequence_index;
        (void)terminal_state;
    }
};

class LineTable final : public LineSink {
public:
    explicit LineTable(uint64_t max_memory_bytes = kDefaultMaxMemoryBytes);

    [[nodiscard]] bool on_row(const LineRow& row) override;
    void on_end_sequence(uint64_t sequence_index, const LineRow& terminal_state) override;

    void set_memory_limit(uint64_t max_memory_bytes) noexcept;
    [[nodiscard]] const std::vector<LineRow>& rows() const noexcept;
    [[nodiscard]] std::vector<LineRow> take_rows() noexcept;
    [[nodiscard]] uint64_t logical_memory_bytes() const noexcept;
    [[nodiscard]] uint64_t allocated_memory_bytes() const noexcept;
    [[nodiscard]] uint64_t end_sequence_count() const noexcept;
    void clear() noexcept;

private:
    std::vector<LineRow> rows_;
    uint64_t max_memory_bytes_;
    uint64_t end_sequences_ = 0;
};

DecodeReport decode_line_stream(std::span<const std::byte> input,
                                LineSink& sink,
                                const DecodeOptions& options = {});

DecodeReport decode_line_table(std::span<const std::byte> input,
                               LineTable& table,
                               const DecodeOptions& options = {});

class StreamDecoder {
public:
    StreamDecoder(LineSink& sink, DecodeOptions options = {});
    ~StreamDecoder();

    StreamDecoder(const StreamDecoder&) = delete;
    StreamDecoder& operator=(const StreamDecoder&) = delete;

    DecodeReport feed(std::span<const std::byte> chunk);
    DecodeReport finish();
    [[nodiscard]] const DecodeReport& report() const noexcept;
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lineflow
