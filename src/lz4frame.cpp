#include "lz4frame/lz4frame.hpp"

#include <cstring>
#include <limits>

#include "lz4_block.hpp"

namespace lz4f {

namespace {

constexpr std::uint32_t kEndMark = 0x00000000U;
constexpr std::uint8_t kFlgVersion = 0x40U;
constexpr std::uint8_t kFlgBlockIndep = 0x20U;
constexpr std::uint8_t kFlgBlockChecksum = 0x10U;
constexpr std::uint8_t kFlgContentSize = 0x08U;
constexpr std::uint8_t kFlgContentChecksum = 0x04U;
constexpr std::uint8_t kFlgDictId = 0x01U;
constexpr std::uint32_t kUncompressedFlag = 0x80000000U;

void putLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFU));
}

void putLe64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFU));
    }
}

std::uint32_t getLe32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t getLe64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    }
    return v;
}

std::size_t maxBlockSizeFor(BlockSizeId id) {
    switch (id) {
        case BlockSizeId::Block64KB:
            return 64U * 1024U;
        case BlockSizeId::Block256KB:
            return 256U * 1024U;
        case BlockSizeId::Block1MB:
            return 1024U * 1024U;
        case BlockSizeId::Block4MB:
            return 4U * 1024U * 1024U;
    }
    return 64U * 1024U;
}

void trimHistory(std::vector<std::uint8_t>& history) {
    if (history.size() > kHistorySize) {
        history.erase(history.begin(),
                      history.begin() +
                          static_cast<std::ptrdiff_t>(history.size() - kHistorySize));
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// FrameCompressor
// ---------------------------------------------------------------------------

FrameCompressor::FrameCompressor() = default;

FrameCompressor::FrameCompressor(const CompressOptions& options) {
    reset(options);
}

FrameCompressor::~FrameCompressor() = default;

void FrameCompressor::reset() {
    reset(CompressOptions{});
}

void FrameCompressor::reset(const CompressOptions& options) {
    if (options.dictionarySize != 0U && options.dictionary == nullptr) {
        fail(ErrorCode::InvalidArgument);
        return;
    }
    if (options.dictId == 0U && options.dictionarySize != 0U) {
        fail(ErrorCode::InvalidArgument);
        return;
    }
    options_ = options;
    output_.clear();
    pending_.clear();
    blockMax_ = maxBlockSizeFor(options.blockSizeId);
    bytesIn_ = 0;
    contentHash_.reset(0);
    started_ = false;
    finished_ = false;
    error_ = ErrorCode::Ok;

    encoder_ = std::make_unique<detail::BlockEncoder>();
    if (options_.blockMode == BlockMode::Dependent &&
        options_.dictionarySize != 0U) {
        encoder_->loadDictionary(options_.dictionary, options_.dictionarySize);
    }
}

void FrameCompressor::fail(ErrorCode code) {
    if (error_ == ErrorCode::Ok) {
        error_ = code;
    }
}

bool FrameCompressor::emitHeader() {
    if (finished_) {
        // New concatenated frame: fresh per-frame hash and block context;
        // dependent-block history never crosses frame boundaries.
        contentHash_.reset(0);
        bytesIn_ = 0;
        encoder_ = std::make_unique<detail::BlockEncoder>();
        if (options_.blockMode == BlockMode::Dependent &&
            options_.dictionarySize != 0U) {
            encoder_->loadDictionary(options_.dictionary,
                                      options_.dictionarySize);
        }
        finished_ = false;
    }
    putLe32(output_, kFrameMagic);

    std::uint8_t flg = kFlgVersion;
    if (options_.blockMode == BlockMode::Independent) {
        flg |= kFlgBlockIndep;
    }
    if (options_.blockChecksum) {
        flg |= kFlgBlockChecksum;
    }
    if (options_.contentChecksum) {
        flg |= kFlgContentChecksum;
    }
    if (options_.contentSize) {
        flg |= kFlgContentSize;
    }
    if (options_.dictId != 0U) {
        flg |= kFlgDictId;
    }
    const std::uint8_t bd = static_cast<std::uint8_t>(
        static_cast<std::uint8_t>(options_.blockSizeId) << 4);

    const std::size_t hcStart = output_.size();
    output_.push_back(flg);
    output_.push_back(bd);
    if (options_.contentSize) {
        putLe64(output_, options_.knownContentSize);
    }
    if (options_.dictId != 0U) {
        putLe32(output_, options_.dictId);
    }
    const std::uint32_t h =
        XxHash32::hash(output_.data() + hcStart, output_.size() - hcStart);
    output_.push_back(static_cast<std::uint8_t>((h >> 8) & 0xFFU));
    started_ = true;
    return true;
}

bool FrameCompressor::emitBlock(const std::uint8_t* data, std::size_t size) {
    std::vector<std::uint8_t> encoded;
    bool ok = true;
    if (options_.blockMode == BlockMode::Dependent) {
        ok = encoder_->encode(data, size, encoded);
        if (ok) {
            encoder_->advanceHistory(data, size);
        }
    } else {
        detail::BlockEncoder local;
        ok = local.encode(data, size, encoded);
    }

    if (!ok) {
        fail(ErrorCode::ContentTooLarge);
        return false;
    }

    if (encoded.size() >= size) {
        putLe32(output_, static_cast<std::uint32_t>(size) | kUncompressedFlag);
        output_.insert(output_.end(), data, data + size);
        if (options_.blockChecksum) {
            putLe32(output_, XxHash32::hash(data, size));
        }
    } else {
        putLe32(output_, static_cast<std::uint32_t>(encoded.size()));
        output_.insert(output_.end(), encoded.begin(), encoded.end());
        if (options_.blockChecksum) {
            putLe32(output_, XxHash32::hash(encoded.data(), encoded.size()));
        }
    }
    return true;
}

bool FrameCompressor::write(const std::uint8_t* data, std::size_t size) {
    if (error_ != ErrorCode::Ok) {
        return false;
    }
    if (size != 0U && data == nullptr) {
        fail(ErrorCode::InvalidArgument);
        return false;
    }
    if (options_.contentSize && bytesIn_ + size > options_.knownContentSize) {
        fail(ErrorCode::ContentSizeMismatch);
        return false;
    }
    if (!started_) {
        emitHeader();
    }
    finished_ = false;

    contentHash_.update(data, size);
    bytesIn_ += size;

    if (size == 0U) {
        return true;
    }
    pending_.insert(pending_.end(), data, data + size);
    while (pending_.size() >= blockMax_) {
        if (!emitBlock(pending_.data(), blockMax_)) {
            return false;
        }
        pending_.erase(pending_.begin(),
                       pending_.begin() +
                           static_cast<std::ptrdiff_t>(blockMax_));
    }
    return true;
}

bool FrameCompressor::writeSkippable(std::uint32_t magic,
                                     const std::uint8_t* data,
                                     std::size_t size) {
    if (error_ != ErrorCode::Ok) {
        return false;
    }
    if (magic < kSkippableMagicMin || magic > kSkippableMagicMax) {
        fail(ErrorCode::InvalidArgument);
        return false;
    }
    if (size > std::numeric_limits<std::uint32_t>::max()) {
        fail(ErrorCode::InvalidArgument);
        return false;
    }
    if (size != 0U && data == nullptr) {
        fail(ErrorCode::InvalidArgument);
        return false;
    }
    if (started_ && !finished_) {
        fail(ErrorCode::UnexpectedState);
        return false;
    }
    putLe32(output_, magic);
    putLe32(output_, static_cast<std::uint32_t>(size));
    output_.insert(output_.end(), data, data + size);
    return true;
}

bool FrameCompressor::finish() {
    if (error_ != ErrorCode::Ok) {
        return false;
    }
    if (options_.contentSize && bytesIn_ != options_.knownContentSize) {
        fail(ErrorCode::ContentSizeMismatch);
        return false;
    }
    if (!started_) {
        emitHeader();
    }
    if (!pending_.empty()) {
        if (!emitBlock(pending_.data(), pending_.size())) {
            return false;
        }
        pending_.clear();
    }
    putLe32(output_, kEndMark);
    if (options_.contentChecksum) {
        putLe32(output_, contentHash_.digest());
    }
    finished_ = true;
    started_ = false;
    return true;
}

void FrameCompressor::drain(std::vector<std::uint8_t>& out) {
    out.insert(out.end(), output_.begin(), output_.end());
    output_.clear();
}

std::vector<std::uint8_t> FrameCompressor::drain() {
    std::vector<std::uint8_t> out;
    drain(out);
    return out;
}

bool compressFrame(const std::uint8_t* data, std::size_t size,
                   const CompressOptions& options,
                   std::vector<std::uint8_t>& out) {
    CompressOptions opts = options;
    if (opts.contentSize) {
        opts.knownContentSize = size;
    }
    FrameCompressor compressor(opts);
    if (!compressor.write(data, size)) {
        return false;
    }
    if (!compressor.finish()) {
        return false;
    }
    compressor.drain(out);
    return compressor.error() == ErrorCode::Ok;
}


const char* errorString(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok:
            return "ok";
        case ErrorCode::InvalidArgument:
            return "invalid argument";
        case ErrorCode::InvalidMagic:
            return "invalid magic number";
        case ErrorCode::UnsupportedFrame:
            return "unsupported frame descriptor";
        case ErrorCode::HeaderChecksumMismatch:
            return "header checksum mismatch";
        case ErrorCode::BlockChecksumMismatch:
            return "block checksum mismatch";
        case ErrorCode::ContentChecksumMismatch:
            return "content checksum mismatch";
        case ErrorCode::ContentSizeMismatch:
            return "content size mismatch";
        case ErrorCode::BlockOutOfRange:
            return "block match offset out of range";
        case ErrorCode::BlockMalformed:
            return "malformed data block";
        case ErrorCode::FrameIncomplete:
            return "incomplete frame";
        case ErrorCode::UnexpectedState:
            return "unexpected stream state";
        case ErrorCode::OutputTooSmall:
            return "decoded block exceeds declared block size";
        case ErrorCode::ContentTooLarge:
            return "content larger than addressable space";
    }
    return "unknown error";
}

// ---------------------------------------------------------------------------
// FrameDecompressor
// ---------------------------------------------------------------------------

FrameDecompressor::FrameDecompressor() = default;

FrameDecompressor::FrameDecompressor(const std::uint8_t* dictionary,
                                     std::size_t size, std::uint32_t dictId) {
    reset(dictionary, size, dictId);
}

FrameDecompressor::~FrameDecompressor() = default;

void FrameDecompressor::reset(const std::uint8_t* dictionary, std::size_t size,
                              std::uint32_t dictId) {
    if (size != 0U && dictionary == nullptr) {
        fail(ErrorCode::InvalidArgument);
        return;
    }
    input_.clear();
    inputPos_ = 0;
    output_.clear();
    history_.clear();
    blockBuf_.clear();
    dictionary_ = dictionary;
    dictionarySize_ = size;
    expectedDictId_ = dictId;
    state_ = State::Magic;
    error_ = ErrorCode::Ok;
    bytesOut_ = 0;
    depBlocks_ = false;
    blockChecksum_ = false;
    contentChecksum_ = false;
    hasContentSize_ = false;
    contentSize_ = 0;
    frameDictId_ = 0;
    maxBlockSize_ = 64U * 1024U;
    contentHash_.reset(0);
    blockSize_ = 0;
    blockRaw_ = false;
    skippableMagic_ = 0;
    sawFrame_ = false;
}

void FrameDecompressor::fail(ErrorCode code) {
    if (error_ == ErrorCode::Ok) {
        error_ = code;
    }
}

std::uint32_t FrameDecompressor::readLe32(std::size_t off) const {
    return getLe32(input_.data() + inputPos_ + off);
}

std::uint64_t FrameDecompressor::readLe64(std::size_t off) const {
    return getLe64(input_.data() + inputPos_ + off);
}

bool FrameDecompressor::consumeField(std::size_t n) {
    if (input_.size() - inputPos_ < n) {
        return false;
    }
    inputPos_ += n;
    return true;
}

void FrameDecompressor::beginNewFrame() {
    depBlocks_ = false;
    blockChecksum_ = false;
    contentChecksum_ = false;
    hasContentSize_ = false;
    contentSize_ = 0;
    frameDictId_ = 0;
    maxBlockSize_ = 64U * 1024U;
    contentHash_.reset(0);
    history_.clear();
    if (dictionarySize_ != 0U) {
        const std::size_t keep =
            dictionarySize_ > kHistorySize ? kHistorySize : dictionarySize_;
        history_.assign(dictionary_ + (dictionarySize_ - keep),
                        dictionary_ + dictionarySize_);
    }
}

bool FrameDecompressor::feed(const std::uint8_t* data, std::size_t size) {
    if (error_ != ErrorCode::Ok) {
        return false;
    }
    if (size != 0U && data == nullptr) {
        fail(ErrorCode::InvalidArgument);
        return false;
    }
    if (inputPos_ > (1U << 20U)) {
        input_.erase(input_.begin(),
                     input_.begin() + static_cast<std::ptrdiff_t>(inputPos_));
        inputPos_ = 0;
    }
    input_.insert(input_.end(), data, data + size);
    return process();
}

void FrameDecompressor::drain(std::vector<std::uint8_t>& out) {
    out.insert(out.end(), output_.begin(), output_.end());
    output_.clear();
}

std::vector<std::uint8_t> FrameDecompressor::drain() {
    std::vector<std::uint8_t> out;
    drain(out);
    return out;
}

bool FrameDecompressor::handleMagic() {
    if (!consumeField(4)) {
        return false;
    }
    const std::uint32_t magic = readLe32(-4);
    if (magic == kFrameMagic) {
        beginNewFrame();
        state_ = State::Header;
        return true;
    }
    if (magic >= kSkippableMagicMin && magic <= kSkippableMagicMax) {
        skippableMagic_ = magic;
        state_ = State::SkippableHeader;
        return true;
    }
    fail(ErrorCode::InvalidMagic);
    return false;
}

bool FrameDecompressor::handleSkippableHeader() {
    if (!consumeField(4)) {
        return false;
    }
    const std::uint32_t len = readLe32(-4);
    blockSize_ = len;
    state_ = State::SkippableBody;
    return true;
}

bool FrameDecompressor::handleSkippableBody() {
    if (input_.size() - inputPos_ < blockSize_) {
        return false;
    }
    if (skippable_) {
        skippable_(skippableMagic_, input_.data() + inputPos_, blockSize_);
    }
    inputPos_ += blockSize_;
    blockSize_ = 0;
    state_ = State::Magic;
    return true;
}

bool FrameDecompressor::handleHeader() {
    // Need FLG + BD before the optional fields' length is known.
    if (input_.size() - inputPos_ < 2) {
        return false;
    }
    const std::uint8_t flg = input_[inputPos_];
    const std::uint8_t bd = input_[inputPos_ + 1];

    if ((flg & 0xC0U) != kFlgVersion) {
        fail(ErrorCode::UnsupportedFrame);
        return false;
    }
    if ((flg & 0x82U) != 0U) {  // reserved bits must be zero
        fail(ErrorCode::UnsupportedFrame);
        return false;
    }
    const std::uint8_t blockMaxId = static_cast<std::uint8_t>(bd >> 4);
    if (blockMaxId < 4U || blockMaxId > 7U || (bd & 0x0FU) != 0U) {
        fail(ErrorCode::UnsupportedFrame);
        return false;
    }

    depBlocks_ = (flg & kFlgBlockIndep) == 0U;
    blockChecksum_ = (flg & kFlgBlockChecksum) != 0U;
    contentChecksum_ = (flg & kFlgContentChecksum) != 0U;
    hasContentSize_ = (flg & kFlgContentSize) != 0U;
    const bool hasDictId = (flg & kFlgDictId) != 0U;
    maxBlockSize_ = maxBlockSizeFor(static_cast<BlockSizeId>(blockMaxId));

    std::size_t hdrLen = 2U + 1U;
    if (hasContentSize_) {
        hdrLen += 8U;
    }
    if (hasDictId) {
        hdrLen += 4U;
    }
    if (input_.size() - inputPos_ < hdrLen) {
        return false;
    }

    std::size_t off = 2U;
    if (hasContentSize_) {
        contentSize_ = readLe64(off);
        off += 8U;
    }
    if (hasDictId) {
        frameDictId_ = readLe32(off);
        off += 4U;
        if (expectedDictId_ != 0U && expectedDictId_ != frameDictId_) {
            fail(ErrorCode::UnsupportedFrame);
            return false;
        }
        if (dictionarySize_ == 0U) {
            fail(ErrorCode::UnsupportedFrame);
            return false;
        }
    }

    const std::uint32_t hh =
        XxHash32::hash(input_.data() + inputPos_, hdrLen - 1U);
    const std::uint8_t expect =
        static_cast<std::uint8_t>((hh >> 8) & 0xFFU);
    if (expect != input_[inputPos_ + hdrLen - 1U]) {
        fail(ErrorCode::HeaderChecksumMismatch);
        return false;
    }
    inputPos_ += hdrLen;
    state_ = State::BlockHeader;
    return true;
}

bool FrameDecompressor::handleBlockHeader() {
    if (!consumeField(4)) {
        return false;
    }
    const std::uint32_t word = readLe32(-4);
    if (word == kEndMark) {
        if (hasContentSize_ && bytesOut_ != contentSize_) {
            fail(ErrorCode::ContentSizeMismatch);
            return false;
        }
        if (!contentChecksum_) {
            sawFrame_ = true;
        }
        state_ = contentChecksum_ ? State::ContentChecksum : State::Magic;
        return true;
    }
    blockRaw_ = (word & kUncompressedFlag) != 0U;
    blockSize_ = word & 0x7FFFFFFFU;
    if (blockSize_ > maxBlockSize_) {
        fail(ErrorCode::BlockMalformed);
        return false;
    }
    state_ = State::BlockBody;
    return true;
}

bool FrameDecompressor::handleBlockBody() {
    const std::size_t need =
        blockSize_ + (blockChecksum_ ? std::size_t{4} : std::size_t{0});
    if (input_.size() - inputPos_ < need) {
        return false;
    }

    const std::uint8_t* blockData = input_.data() + inputPos_;
    if (blockChecksum_) {
        const std::uint32_t stored = getLe32(blockData + blockSize_);
        const std::uint32_t actual = XxHash32::hash(blockData, blockSize_);
        if (stored != actual) {
            fail(ErrorCode::BlockChecksumMismatch);
            return false;
        }
    }

    if (hasContentSize_ && bytesOut_ + blockSize_ > contentSize_) {
        fail(ErrorCode::ContentSizeMismatch);
        return false;
    }

    blockBuf_.clear();
    if (blockRaw_) {
        blockBuf_.insert(blockBuf_.end(), blockData, blockData + blockSize_);
    } else {
        blockBuf_.reserve(history_.size() + maxBlockSize_);
        blockBuf_.insert(blockBuf_.end(), history_.begin(), history_.end());
        const std::size_t histSize = history_.size();
        const detail::BlockDecodeError derr = detail::decodeBlock(
            blockData, blockSize_, blockBuf_, histSize, maxBlockSize_);
        if (derr != detail::BlockDecodeError::Ok) {
            switch (derr) {
                case detail::BlockDecodeError::OutOfRangeOffset:
                    fail(ErrorCode::BlockOutOfRange);
                    break;
                case detail::BlockDecodeError::OutputTooSmall:
                    fail(ErrorCode::OutputTooSmall);
                    break;
                default:
                    fail(ErrorCode::BlockMalformed);
                    break;
            }
            return false;
        }
    }

    const std::size_t produced = blockBuf_.size() - history_.size();
    if (produced > maxBlockSize_) {
        fail(ErrorCode::OutputTooSmall);
        return false;
    }
    if (hasContentSize_ && bytesOut_ + produced > contentSize_) {
        fail(ErrorCode::ContentSizeMismatch);
        return false;
    }

    contentHash_.update(blockBuf_.data() + history_.size(), produced);
    output_.insert(output_.end(), blockBuf_.begin() +
                                      static_cast<std::ptrdiff_t>(history_.size()),
                   blockBuf_.end());
    bytesOut_ += produced;

    if (depBlocks_) {
        history_.insert(history_.end(),
                        blockBuf_.begin() +
                            static_cast<std::ptrdiff_t>(history_.size()),
                        blockBuf_.end());
        trimHistory(history_);
    } else {
        if (dictionarySize_ != 0U) {
            // Independent blocks still keep the external dictionary as the
            // fixed prefix, but never accumulate decoded content.
            const std::size_t keep = dictionarySize_ > kHistorySize
                                         ? kHistorySize
                                         : dictionarySize_;
            history_.assign(dictionary_ + (dictionarySize_ - keep),
                            dictionary_ + dictionarySize_);
        } else {
            history_.clear();
        }
    }

    inputPos_ += need;
    blockSize_ = 0;
    state_ = State::BlockHeader;
    return true;
}

bool FrameDecompressor::handleContentChecksum() {
    if (!consumeField(4)) {
        return false;
    }
    const std::uint32_t stored = readLe32(-4);
    const std::uint32_t actual = contentHash_.digest();
    if (stored != actual) {
        fail(ErrorCode::ContentChecksumMismatch);
        return false;
    }
    sawFrame_ = true;
    state_ = State::Magic;
    return true;
}

bool FrameDecompressor::process() {
    while (error_ == ErrorCode::Ok) {
        bool progressed;
        switch (state_) {
            case State::Magic:
                progressed = handleMagic();
                break;
            case State::Header:
                progressed = handleHeader();
                break;
            case State::BlockHeader:
                progressed = handleBlockHeader();
                break;
            case State::BlockBody:
                progressed = handleBlockBody();
                break;
            case State::ContentChecksum:
                progressed = handleContentChecksum();
                break;
            case State::SkippableHeader:
                progressed = handleSkippableHeader();
                break;
            case State::SkippableBody:
                progressed = handleSkippableBody();
                break;
            default:
                fail(ErrorCode::UnexpectedState);
                return false;
        }
        if (!progressed) {
            return error_ == ErrorCode::Ok;
        }
        if (state_ == State::Magic && inputPos_ >= input_.size()) {
            return true;
        }
    }
    return false;
}

bool decompressFrame(const std::uint8_t* data, std::size_t size,
                     std::vector<std::uint8_t>& out) {
    return decompressFrame(data, size, nullptr, 0, out);
}

bool decompressFrame(const std::uint8_t* data, std::size_t size,
                     const std::uint8_t* dictionary, std::size_t dictSize,
                     std::vector<std::uint8_t>& out) {
    FrameDecompressor decoder(dictionary, dictSize);
    if (!decoder.feed(data, size)) {
        return false;
    }
    if (!decoder.frameFinished()) {
        return false;
    }
    decoder.drain(out);
    return true;
}

}  // namespace lz4f
