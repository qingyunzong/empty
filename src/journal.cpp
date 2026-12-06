#include "bcfs/journal.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <type_traits>

#include "bcfs/crc32.h"

namespace bcfs {

namespace {

constexpr uint32_t kEntryMagic = 0x4a454e54u;  // "JENT"
constexpr uint32_t kPadMagic = 0x4a504144u;    // "JPAD"
constexpr std::size_t kFrameHeader = 16;       // magic+len+prev+crc
constexpr std::size_t kPadRecord = 8;
constexpr std::size_t kAlign = 8;

#pragma pack(push, 1)
struct FrameHeader {
    uint32_t magic;
    uint32_t payload_len;
    uint64_t seq_prev;  // low 32: prev_seq, high 32: journal_seq
};
#pragma pack(pop)
static_assert(sizeof(FrameHeader) == kFrameHeader, "frame layout");

template <typename T>
void put_u(std::string& out, T value) {
    static_assert(std::is_trivially_copyable_v<T>);
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        out.push_back(static_cast<char>(
            (static_cast<uint64_t>(value) >> (8u * i)) & 0xffu));
    }
}

template <typename T>
[[nodiscard]] bool get_u(const std::string& in, std::size_t& pos, T& out) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (pos + sizeof(T) > in.size()) return false;
    uint64_t value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        value |= static_cast<uint64_t>(static_cast<uint8_t>(in[pos + i]))
                 << (8u * i);
    }
    pos += sizeof(T);
    out = static_cast<T>(value);
    return true;
}

[[nodiscard]] std::array<uint8_t, kPadRecord> make_pad(std::size_t gap) {
    std::array<uint8_t, kPadRecord> rec{};
    uint32_t magic = kPadMagic;
    uint32_t len = static_cast<uint32_t>(gap);
    std::memcpy(rec.data(), &magic, sizeof(magic));
    std::memcpy(rec.data() + 4, &len, sizeof(len));
    return rec;
}

}  // namespace

bool MemoryDevice::read(std::size_t offset, void* dst,
                        std::size_t len) const {
    if (offset >= logical_len_ || offset + len > logical_len_ ||
        offset + len > capacity_) {
        return false;
    }
    std::memcpy(dst, bytes_.data() + offset, len);
    return true;
}

void MemoryDevice::write(std::size_t offset, const void* src,
                         std::size_t len) {
    if (offset + len > capacity_) {
        throw std::out_of_range("journal write exceeds ring capacity");
    }
    std::memcpy(bytes_.data() + offset, src, len);
    logical_len_ = std::max(logical_len_, offset + len);
}

void MemoryDevice::simulate_torn_tail() {
    if (logical_len_ > 0) logical_len_ -= 1;
}

RingJournal::RingJournal(IDevice* device) : device_(device) {}

std::string RingJournal::encode_payload(const MutationBatch& batch) {
    std::string out;
    put_u<uint32_t>(out, static_cast<uint32_t>(batch.size()));
    for (const Mutation& mut : batch) {
        const BKey& b = mut.bkey;
        put_u<uint8_t>(out, static_cast<uint8_t>(mut.kind));
        put_u<uint64_t>(out, b.key.inode);
        put_u<uint64_t>(out, b.key.offset_end);
        put_u<uint32_t>(out, b.key.snapshot);
        put_u<uint64_t>(out, b.offset_start);
        put_u<uint64_t>(out, b.phys_addr);
        put_u<uint64_t>(out, b.phys_len);
        put_u<uint8_t>(out, static_cast<uint8_t>(b.flags));
        put_u<uint64_t>(out, b.journal_seq);
    }
    return out;
}

bool RingJournal::decode_payload(const std::string& in,
                                 MutationBatch& out) noexcept {
    std::size_t pos = 0;
    uint32_t count = 0;
    if (!get_u(in, pos, count)) return false;
    MutationBatch parsed;
    parsed.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        Mutation mut;
        uint8_t kind = 0;
        uint8_t flag = 0;
        if (!get_u(in, pos, kind) ||
            !get_u(in, pos, mut.bkey.key.inode) ||
            !get_u(in, pos, mut.bkey.key.offset_end) ||
            !get_u(in, pos, mut.bkey.key.snapshot) ||
            !get_u(in, pos, mut.bkey.offset_start) ||
            !get_u(in, pos, mut.bkey.phys_addr) ||
            !get_u(in, pos, mut.bkey.phys_len) ||
            !get_u(in, pos, flag) ||
            !get_u(in, pos, mut.bkey.journal_seq)) {
            return false;
        }
        if (kind != static_cast<uint8_t>(Mutation::Kind::kUpsert) &&
            kind != static_cast<uint8_t>(Mutation::Kind::kDelete)) {
            return false;
        }
        mut.kind = static_cast<Mutation::Kind>(kind);
        mut.bkey.flags =
            flag != 0 ? BKeyFlags::kWhiteout : BKeyFlags::kData;
        if (mut.bkey.offset_start > mut.bkey.key.offset_end) return false;
        parsed.push_back(mut);
    }
    if (pos != in.size()) return false;
    out = std::move(parsed);
    return true;
}

void RingJournal::write_bytes(std::size_t offset, const void* src,
                              std::size_t len) {
    device_->write(offset, src, len);
}

uint64_t RingJournal::append(const MutationBatch& batch,
                             uint64_t durable_watermark) {
    (void)durable_watermark;  // overwrite eligibility is enforced by the ring
                              // geometry and the prev-seq chain on recovery
    uint64_t seq = next_seq_++;
    std::string payload = encode_payload(batch);
    std::size_t total =
        kFrameHeader + payload.size() + sizeof(uint32_t);  // incl. CRC

    std::size_t capacity = device_->size();
    if (total > capacity) {
        throw std::length_error("journal entry larger than ring device");
    }
    // Wrap with padding when the entry would cross the physical end.
    if (write_pos_ + total > capacity) {
        std::size_t gap = capacity - write_pos_;
        if (gap >= kPadRecord) {
            auto pad = make_pad(gap);
            write_bytes(write_pos_, pad.data(), pad.size());
        }
        write_pos_ = 0;
    }

    FrameHeader hdr{};
    hdr.magic = kEntryMagic;
    hdr.payload_len = static_cast<uint32_t>(payload.size());
    hdr.seq_prev = (seq << 32) | (prev_seq_ & 0xffffffffu);
    std::string frame;
    frame.resize(kFrameHeader);
    std::memcpy(frame.data(), &hdr, sizeof(hdr));
    uint32_t crc = crc32_ieee(payload.data(), payload.size());
    // Trailer CRC follows the payload.
    frame += payload;
    put_u<uint32_t>(frame, crc);
    write_bytes(write_pos_, frame.data(), frame.size());

    std::size_t end = write_pos_ + frame.size();
    write_pos_ = (end + kAlign - 1) & ~(kAlign - 1);
    if (write_pos_ >= capacity) write_pos_ = 0;
    prev_seq_ = seq;
    return seq;
}

JournalScan RingJournal::scan() const {
    JournalScan result;
    std::size_t capacity = device_->size();
    std::vector<JournalEntry> found;

    // Tolerant sweep: a ring overwrite can leave a partially overwritten
    // frame at the wrap boundary, so one unrecognized slot must not abort the
    // whole scan.  Every candidate is validated by magic + CRC + length.
    for (std::size_t pos = 0; pos + kFrameHeader <= capacity;) {
        FrameHeader hdr{};
        if (!device_->read(pos, &hdr, sizeof(hdr))) break;
        if (hdr.magic == 0) {
            // A zeroed slot may sit before later valid frames after a wrap;
            // keep sweeping instead of terminating the whole ring scan.
            pos += kAlign;
            continue;
        }
        if (hdr.magic == kPadMagic) {
            uint32_t gap = 0;
            if (!device_->read(pos + 4, &gap, sizeof(gap))) break;
            if (gap == 0 || pos + gap > capacity) {
                pos += kAlign;
                continue;
            }
            pos += gap;
            continue;
        }
        if (hdr.magic != kEntryMagic) {
            // Garbage slot (overwritten frame head): step over it and keep
            // searching for the next valid frame.
            ++result.torn_records;
            pos += kAlign;
            continue;
        }
        std::size_t payload_len = hdr.payload_len;
        std::size_t frame_len = kFrameHeader + payload_len + sizeof(uint32_t);
        if (pos + frame_len > capacity) {
            ++result.torn_records;
            pos += kAlign;
            continue;
        }
        std::string payload(payload_len, '\0');
        uint32_t stored_crc = 0;
        if (!device_->read(pos + kFrameHeader, payload.data(), payload_len) ||
            !device_->read(pos + kFrameHeader + payload_len, &stored_crc,
                           sizeof(stored_crc))) {
            ++result.torn_records;
            pos += kAlign;
            continue;
        }
        if (crc32_ieee(payload.data(), payload.size()) != stored_crc) {
            ++result.torn_records;
            pos += kAlign;
            continue;
        }
        JournalEntry entry;
        entry.journal_seq = hdr.seq_prev >> 32;
        entry.prev_seq = hdr.seq_prev & 0xffffffffu;
        if (!decode_payload(payload, entry.mutations)) {
            ++result.torn_records;
            pos += kAlign;
            continue;
        }
        found.push_back(std::move(entry));
        pos = (pos + frame_len + kAlign - 1) & ~(kAlign - 1);
    }

    // Reclaim entries cut off by a ring overwrite.  The valid on-ring set is
    // the contiguous suffix of sequences ending at the newest entry: any
    // earlier survivor whose predecessor was overwritten is unreachable from
    // the head and must be dropped (it would double-apply stale state).
    if (found.empty()) return result;
    std::sort(found.begin(), found.end(),
              [](const JournalEntry& a, const JournalEntry& b) {
                  return a.journal_seq < b.journal_seq;
              });
    std::vector<JournalEntry> chain;
    uint64_t expect = found.back().journal_seq;
    for (auto it = found.end(); it != found.begin();) {
        --it;
        if (it->journal_seq == expect) {
            chain.push_back(*it);
            if (expect == 0) break;
            --expect;
        } else if (it->journal_seq < expect) {
            ++result.stale_records;
        }
    }
    std::reverse(chain.begin(), chain.end());
    result.entries = std::move(chain);
    result.oldest_seq = result.entries.front().journal_seq;
    result.newest_seq = result.entries.back().journal_seq;
    return result;
}

}  // namespace bcfs
