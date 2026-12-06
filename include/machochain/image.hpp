#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "machochain/error.hpp"

namespace machochain {

// One mapped Mach-O segment in a flat, mutable memory image. The segment's
// bytes are indexed by offset from the segment start (which is how chain
// page starts and next strides address slots). `vmAddr` is the link-time
// virtual address of the segment (used for PTR_64 rebase target math).
class SegmentImage {
public:
    SegmentImage() = default;
    SegmentImage(std::string name, uint64_t vmAddr, std::vector<uint8_t> bytes)
        : name_(std::move(name)), vmAddr_(vmAddr), bytes_(std::move(bytes)) {}

    const std::string& name() const { return name_; }
    uint64_t vmAddr() const { return vmAddr_; }
    void setVmAddr(uint64_t vmAddr) { vmAddr_ = vmAddr; }

    std::vector<uint8_t>& bytes() { return bytes_; }
    const std::vector<uint8_t>& bytes() const { return bytes_; }
    std::size_t size() const { return bytes_.size(); }
    uint8_t* data() { return bytes_.data(); }
    const uint8_t* data() const { return bytes_.data(); }

    uint64_t readSlot64(std::size_t offset) const {
        if (offset + 8 > bytes_.size()) {
            throw Error("slot read outside segment");
        }
        uint64_t value = 0;
        for (int i = 0; i < 8; ++i) {
            value |= static_cast<uint64_t>(bytes_[offset + static_cast<std::size_t>(i)])
                     << (8 * i);
        }
        return value;
    }

    void writeSlot64(std::size_t offset, uint64_t value) {
        if (offset + 8 > bytes_.size()) {
            throw Error("slot write outside segment");
        }
        for (int i = 0; i < 8; ++i) {
            bytes_[offset + static_cast<std::size_t>(i)] =
                static_cast<uint8_t>((value >> (8 * i)) & 0xFFu);
        }
    }

private:
    std::string name_;
    uint64_t vmAddr_ = 0;
    std::vector<uint8_t> bytes_;
};

// A flat in-memory Mach-O image: an ordered list of segments in load-command
// order. Chain segment indices in dyld_chained_starts_in_image refer to this
// same segment ordering (a seg_info_offset of 0 means "no chains").
class MemoryImage {
public:
    MemoryImage() = default;

    uint32_t addSegment(std::string name, uint64_t vmAddr, std::vector<uint8_t> bytes) {
        const uint32_t index = static_cast<uint32_t>(segments_.size());
        segments_.emplace_back(std::move(name), vmAddr, std::move(bytes));
        return index;
    }

    std::vector<SegmentImage>& segments() { return segments_; }
    const std::vector<SegmentImage>& segments() const { return segments_; }

    SegmentImage& segment(uint32_t index) {
        if (index >= segments_.size()) {
            throw Error("segment index out of range");
        }
        return segments_[index];
    }

    const SegmentImage& segment(uint32_t index) const {
        if (index >= segments_.size()) {
            throw Error("segment index out of range");
        }
        return segments_[index];
    }

private:
    std::vector<SegmentImage> segments_;
};

} // namespace machochain
