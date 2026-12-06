#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace drbdal {

inline constexpr uint32_t kBlockSize = 4096u;
inline constexpr uint32_t kExtentBlocks = 1024u;  // 4 MiB extent / 4 KiB block

inline constexpr uint32_t kAlRecordMagic = 0x414c3031u;  // "AL01"
inline constexpr uint32_t kAlHeaderMagic = 0x414c4831u;  // "ALH1"
inline constexpr uint32_t kAlFormatVersion = 1u;
inline constexpr uint32_t kAlRecordSize = 48u;
inline constexpr uint32_t kAlHeaderSize = 4096u;

inline constexpr uint64_t kInvalidExtent = UINT64_MAX;

using ExtentId = uint64_t;
using BlockId = uint64_t;

enum class AlStatus {
    Ok = 0,
    Starved,           // all slots are pinned by in-flight I/O
    InvalidArgument,
    CorruptLog,
    IoError,
};

class AlError : public std::runtime_error {
public:
    explicit AlError(const std::string& message);
    AlError(AlStatus status, const std::string& message);

    AlStatus status() const noexcept;

private:
    AlStatus status_;
};

}  // namespace drbdal
