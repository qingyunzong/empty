#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace sj {

// 嵌入式块设备抽象。实现方需保证：
//  - pwrite/pread 以偏移为界进行定长读写；
//  - fsync 返回成功后，此前所有写入在“掉电”后仍然可见；
//  - truncate 之后，[offset, capacity) 区间在掉电后读取为零。
class IBlockDevice {
public:
    virtual ~IBlockDevice() = default;

    virtual uint64_t capacity() const = 0;
    virtual void pwrite(uint64_t offset, std::span<const uint8_t> data) = 0;
    virtual void pread(uint64_t offset, std::span<uint8_t> out) = 0;
    virtual void fsync() = 0;
    virtual void truncate(uint64_t offset) = 0;
};

}  // namespace sj
