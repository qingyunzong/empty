#include "lsfs/dir_codec.hpp"

#include <map>

namespace lsfs {

namespace {

class PayloadWriter {
public:
    void u8(std::uint8_t value) { out_.push_back(value); }
    void u32(std::uint32_t value) {
        std::uint8_t bytes[4];
        putU32(bytes, value);
        out_.insert(out_.end(), bytes, bytes + 4);
    }
    void bytes(const std::string& value) {
        out_.insert(out_.end(), value.data(), value.data() + value.size());
    }
    std::vector<std::uint8_t> take() { return std::move(out_); }

private:
    std::vector<std::uint8_t> out_;
};

class PayloadReader {
public:
    explicit PayloadReader(const std::vector<std::uint8_t>& data)
        : data_(data) {}

    bool u8(std::uint8_t& value) {
        if (pos_ + 1 > data_.size()) return false;
        value = data_[pos_++];
        return true;
    }
    bool u32(std::uint32_t& value) {
        if (pos_ + 4 > data_.size()) return false;
        value = getU32(data_.data() + pos_);
        pos_ += 4;
        return true;
    }
    bool name(std::string& value) {
        std::uint8_t length = 0;
        if (!u8(length)) return false;
        if (pos_ + length > data_.size()) return false;
        value.assign(reinterpret_cast<const char*>(data_.data() + pos_),
                     length);
        pos_ += length;
        return true;
    }

private:
    const std::vector<std::uint8_t>& data_;
    std::size_t pos_ = 0;
};

}  // namespace

std::vector<std::uint8_t> encodeEntryPayload(const EntryRecord& entry) {
    PayloadWriter writer;
    writer.u8(entry.kind);
    writer.u32(entry.inode);
    writer.u8(static_cast<std::uint8_t>(entry.name.size()));
    writer.bytes(entry.name);
    if (entry.kind == KIND_DIRECTORY) {
        writer.u32(entry.dirBlock0);
        writer.u32(entry.dirBlock1);
    } else if (entry.kind == KIND_FILE) {
        writer.u32(entry.size);
        writer.u32(entry.hasHead ? entry.headBlock : NO_DATA_BLOCK);
        writer.u32(entry.headOrdinal);
    }
    return writer.take();
}

bool decodeEntryPayload(const std::vector<std::uint8_t>& payload,
                        EntryRecord& entry) {
    PayloadReader reader(payload);
    std::uint8_t kind = 0;
    std::uint32_t inode = 0;
    if (!reader.u8(kind) || !reader.u32(inode)) return false;
    if (kind != KIND_DIRECTORY && kind != KIND_FILE) return false;
    entry.kind = kind;
    entry.inode = inode;
    if (!reader.name(entry.name)) return false;
    if (kind == KIND_DIRECTORY) {
        if (!reader.u32(entry.dirBlock0) || !reader.u32(entry.dirBlock1)) {
            return false;
        }
    } else {
        std::uint32_t head = NO_DATA_BLOCK;
        if (!reader.u32(entry.size) || !reader.u32(head) ||
            !reader.u32(entry.headOrdinal)) {
            return false;
        }
        entry.headBlock = head;
        entry.hasHead = (head != NO_DATA_BLOCK);
    }
    return true;
}

Tag makeEntryTag(const EntryRecord& entry) {
    Tag tag;
    tag.type = TAG_UPSERT;
    tag.id = static_cast<std::uint8_t>(entry.inode & 0xFFu);
    tag.payload = encodeEntryPayload(entry);
    return tag;
}

std::vector<Tag> foldDirectoryTags(const std::vector<Tag>& history) {
    std::map<std::uint32_t, Tag> latest;
    for (const Tag& tag : history) {
        if (tag.type == TAG_UPSERT) {
            EntryRecord entry;
            if (!decodeEntryPayload(tag.payload, entry)) continue;
            latest[entry.inode] = tag;
        } else if (tag.type == TAG_DELETE) {
            std::uint32_t inode = 0;
            if (parseDeleteTag(tag, inode)) latest.erase(inode);
        }
    }
    std::vector<Tag> folded;
    folded.reserve(latest.size());
    for (auto& [inode, tag] : latest) {
        (void)inode;
        folded.push_back(std::move(tag));
    }
    return folded;
}

}  // namespace lsfs
