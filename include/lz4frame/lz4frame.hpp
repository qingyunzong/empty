#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "lz4frame/xxhash32.hpp"

namespace lz4f {

namespace detail {
class BlockEncoder;
}

// LZ4 Frame Format specification version implemented here: v1.6.1.

inline constexpr std::uint32_t kFrameMagic = 0x184D2204U;
inline constexpr std::uint32_t kSkippableMagicMin = 0x184D2A50U;
inline constexpr std::uint32_t kSkippableMagicMax = 0x184D2A5FU;
inline constexpr std::size_t kHistorySize = 64U * 1024U;       // 64 KiB window
inline constexpr std::size_t kMaxBlockSize = 4U * 1024U * 1024U;

enum class BlockMode : std::uint8_t {
    Independent = 0,
    Dependent = 1,
};

enum class BlockSizeId : std::uint8_t {
    Block64KB = 4,
    Block256KB = 5,
    Block1MB = 6,
    Block4MB = 7,
};

enum class ErrorCode : std::uint8_t {
    Ok = 0,
    InvalidArgument,
    InvalidMagic,
    UnsupportedFrame,
    HeaderChecksumMismatch,
    BlockChecksumMismatch,
    ContentChecksumMismatch,
    ContentSizeMismatch,
    BlockOutOfRange,
    BlockMalformed,
    FrameIncomplete,
    UnexpectedState,
    OutputTooSmall,
    ContentTooLarge,
};

const char* errorString(ErrorCode code) noexcept;

struct CompressOptions {
    BlockMode blockMode = BlockMode::Independent;
    BlockSizeId blockSizeId = BlockSizeId::Block64KB;
    bool blockChecksum = false;
    bool contentChecksum = true;
    bool contentSize = false;
    // Total uncompressed size, used when contentSize is enabled. Required for
    // correct streaming output; the one-shot helper fills it automatically.
    std::uint64_t knownContentSize = 0;
    std::uint32_t dictId = 0;          // 0 means "no dictionary"
    const std::uint8_t* dictionary = nullptr;
    std::size_t dictionarySize = 0;
};

// Incremental LZ4 frame compressor. Data may be supplied in chunks of any
// size (including one byte at a time); output is emitted from drain().
class FrameCompressor {
public:
    FrameCompressor();
    explicit FrameCompressor(const CompressOptions& options);
    ~FrameCompressor();

    void reset(const CompressOptions& options);
    void reset();

    // Feed uncompressed content. Returns false and latches an error on failure.
    bool write(const std::uint8_t* data, std::size_t size);
    bool write(const std::string& data) {
        return write(reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
    }

    // Emit a skippable frame. Allowed before the first data frame or after
    // finish(), between concatenated frames.
    bool writeSkippable(std::uint32_t magic, const std::uint8_t* data, std::size_t size);

    // Finalize the current data frame (EndMark + optional content checksum).
    bool finish();

    // Append produced bytes to out; safe to call at any point.
    void drain(std::vector<std::uint8_t>& out);
    std::vector<std::uint8_t> drain();

    std::uint64_t bytesIn() const noexcept { return bytesIn_; }
    ErrorCode error() const noexcept { return error_; }

private:
    void fail(ErrorCode code);
    bool emitHeader();
    bool emitBlock(const std::uint8_t* data, std::size_t size);
    void carryHistory(const std::uint8_t* data, std::size_t size);

    CompressOptions options_{};
    std::vector<std::uint8_t> output_;
    std::vector<std::uint8_t> pending_;
    std::unique_ptr<detail::BlockEncoder> encoder_;
    std::uint64_t bytesIn_ = 0;
    std::size_t blockMax_ = 64U * 1024U;
    XxHash32 contentHash_{0};
    bool started_ = false;
    bool finished_ = false;
    ErrorCode error_ = ErrorCode::Ok;
};

// One-shot helper: compress one complete frame.
bool compressFrame(const std::uint8_t* data, std::size_t size,
                   const CompressOptions& options,
                   std::vector<std::uint8_t>& out);

// Incremental LZ4 frame decompressor. Accepts arbitrary input fragmentation,
// transparently skips skippable frames and concatenated frames.
class FrameDecompressor {
public:
    using SkippableCallback =
        std::function<void(std::uint32_t magic, const std::uint8_t* payload,
                           std::size_t size)>;

    FrameDecompressor();
    explicit FrameDecompressor(const std::uint8_t* dictionary, std::size_t size,
                               std::uint32_t dictId = 0);
    ~FrameDecompressor();

    void reset(const std::uint8_t* dictionary = nullptr, std::size_t size = 0,
               std::uint32_t dictId = 0);

    void setSkippableCallback(SkippableCallback cb) { skippable_ = std::move(cb); }

    // Feed compressed bytes (any fragmentation). Returns false on error.
    bool feed(const std::uint8_t* data, std::size_t size);

    // Append decompressed content to out; safe to call at any point.
    void drain(std::vector<std::uint8_t>& out);
    std::vector<std::uint8_t> drain();

    // True once a complete frame has been processed and more input is allowed.
    bool frameFinished() const noexcept { return sawFrame_; }
    ErrorCode error() const noexcept { return error_; }
    std::uint64_t bytesOut() const noexcept { return bytesOut_; }

private:
    enum class State : std::uint8_t {
        Magic,
        Header,
        BlockHeader,
        BlockBody,
        ContentChecksum,
        SkippableHeader,
        SkippableBody,
    };

    void fail(ErrorCode code);
    void beginNewFrame();
    bool process();
    bool consumeField(std::size_t n);
    std::uint32_t readLe32(std::size_t off) const;
    std::uint64_t readLe64(std::size_t off) const;
    bool handleMagic();
    bool handleHeader();
    bool handleBlockHeader();
    bool handleBlockBody();
    bool handleContentChecksum();
    bool handleSkippableHeader();
    bool handleSkippableBody();

    std::vector<std::uint8_t> input_;
    std::size_t inputPos_ = 0;
    std::vector<std::uint8_t> output_;
    std::vector<std::uint8_t> history_;   // last <= 64 KiB decoded bytes
    std::vector<std::uint8_t> blockBuf_;
    const std::uint8_t* dictionary_ = nullptr;
    std::size_t dictionarySize_ = 0;
    std::uint32_t expectedDictId_ = 0;
    SkippableCallback skippable_;

    State state_ = State::Magic;
    ErrorCode error_ = ErrorCode::Ok;
    std::uint64_t bytesOut_ = 0;

    // Parsed frame descriptor.
    bool depBlocks_ = false;
    bool blockChecksum_ = false;
    bool contentChecksum_ = false;
    bool hasContentSize_ = false;
    std::uint64_t contentSize_ = 0;
    std::uint32_t frameDictId_ = 0;
    std::size_t maxBlockSize_ = 64U * 1024U;
    XxHash32 contentHash_{0};

    // Current block state.
    std::uint32_t blockSize_ = 0;
    bool blockRaw_ = false;
    std::uint32_t skippableMagic_ = 0;
    bool sawFrame_ = false;
};

// One-shot helper: decompress all frames/skippable frames in the buffer.
bool decompressFrame(const std::uint8_t* data, std::size_t size,
                     std::vector<std::uint8_t>& out);
bool decompressFrame(const std::uint8_t* data, std::size_t size,
                     const std::uint8_t* dictionary, std::size_t dictSize,
                     std::vector<std::uint8_t>& out);

}  // namespace lz4f
