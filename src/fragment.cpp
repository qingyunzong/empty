#include "sixlowpan/fragment.hpp"

#include <cstring>

namespace sixlowpan {
namespace {

void writeFragHeader(Bytes& frame, uint8_t dispatch, uint16_t datagramSize,
                     uint16_t tag) {
    frame.push_back(static_cast<uint8_t>(dispatch |
                                        ((datagramSize >> 8) & 0x07)));
    frame.push_back(static_cast<uint8_t>(datagramSize & 0xFF));
    frame.push_back(static_cast<uint8_t>(tag >> 8));
    frame.push_back(static_cast<uint8_t>(tag & 0xFF));
}

uint16_t readSize(const uint8_t* data) {
    return static_cast<uint16_t>(((data[0] & 0x07) << 8) | data[1]);
}

uint16_t readTag(const uint8_t* data) {
    return static_cast<uint16_t>((data[2] << 8) | data[3]);
}

}  // namespace

Fragmenter::Fragmenter(FragmentConfig config)
    : config_(config), tag_(config.initialTag) {}

Status Fragmenter::fragment(const Bytes& datagram, std::vector<Bytes>& frames) {
    frames.clear();
    if (datagram.empty()) {
        return Status::BadLength;
    }
    if (datagram.size() > 0x7FF) {
        return Status::Oversize;
    }
    if (config_.framePayloadSize <= kFragHeaderSize) {
        return Status::BadLength;
    }

    const std::size_t maxPayload = config_.framePayloadSize - kFragHeaderSize;
    const std::size_t grid = (maxPayload / 8) * 8;
    if (grid == 0) {
        return Status::BadLength;
    }

    const uint16_t datagramSize = static_cast<uint16_t>(datagram.size());
    const uint16_t tag = tag_++;
    std::size_t offset = 0;
    bool first = true;

    while (offset < datagram.size()) {
        std::size_t remaining = datagram.size() - offset;
        std::size_t chunk;
        if (first) {
            chunk = remaining < grid ? remaining : grid;
        } else if (remaining <= grid) {
            chunk = remaining;  // last fragment, no 8-octet alignment required
        } else {
            chunk = grid;
        }

        Bytes frame;
        frame.reserve(kFragHeaderSize + chunk);
        writeFragHeader(frame, first ? kFrag1Dispatch : kFragnDispatch,
                        datagramSize, tag);
        frame.insert(frame.end(),
                     datagram.begin() + static_cast<std::ptrdiff_t>(offset),
                     datagram.begin() +
                         static_cast<std::ptrdiff_t>(offset + chunk));
        frames.push_back(std::move(frame));

        if (!first && remaining > grid && (chunk % 8) != 0) {
            return Status::BadLength;
        }
        offset += chunk;
        first = false;
    }
    return Status::Ok;
}

Reassembler::Reassembler() : clock_(std::make_shared<SteadyClock>()) {}

Reassembler::Reassembler(std::shared_ptr<IClock> clock)
    : clock_(clock ? std::move(clock) : std::make_shared<SteadyClock>()) {}

void Reassembler::reset() {
    slots_.clear();
}

void Reassembler::purgeExpired() {
    const uint64_t now = clock_->nowMs();
    for (auto it = slots_.begin(); it != slots_.end();) {
        if (now - it->second.startedAtMs >= kReassemblyTimeoutMs) {
            it = slots_.erase(it);
        } else {
            ++it;
        }
    }
}

const ReassemblySlot* Reassembler::findSlot(const ReasmKey& key) const {
    auto it = slots_.find(key);
    return it == slots_.end() ? nullptr : &it->second;
}

bool Reassembler::placeFragment(ReassemblySlot& slot, const uint8_t* payload,
                                std::size_t payloadLength, bool first,
                                std::size_t& offsetOut) {
    if (payloadLength == 0 || slot.grid == 0) {
        return false;
    }
    if (first) {
        offsetOut = 0;
    } else {
        // RFC 4944 FRAGN headers carry no offset: every fragment except the
        // last occupies a fixed 8-octet-aligned grid slot, and only the final
        // fragment may be shorter. Reassembly therefore places each incoming
        // slice into the first grid slot whose full span is still free, which
        // is order-independent for the equally-sized interior fragments.
        const std::size_t grid = slot.grid;
        bool placed = false;
        auto spanFreeAt = [&](std::size_t candidate) {
            for (std::size_t i = 0; i < payloadLength; ++i) {
                if (slot.received[candidate + i]) {
                    return false;
                }
            }
            return true;
        };

        if (payloadLength < grid) {
            // The single short final fragment has a deterministic position.
            const std::size_t tail = slot.datagramSize - payloadLength;
            if (tail >= grid && spanFreeAt(tail)) {
                offsetOut = tail;
                placed = true;
            }
        } else {
            for (std::size_t candidate = grid;
                 candidate + payloadLength <= slot.datagramSize;
                 candidate += grid) {
                if (spanFreeAt(candidate)) {
                    offsetOut = candidate;
                    placed = true;
                    break;
                }
            }
        }
        if (!placed) {
            // No free slot can host this fragment: it overlaps already
            // received data (a replay or a crafted adversarial fragment).
            return false;
        }
    }

    for (std::size_t i = 0; i < payloadLength; ++i) {
        slot.buffer[offsetOut + i] = payload[i];
        slot.received[offsetOut + i] = true;
    }
    slot.filled += payloadLength;
    return true;
}

Status Reassembler::handleFrag1(const uint8_t* data, std::size_t length,
                                const ReasmKey& key, uint64_t nowMs,
                                Bytes& output) {
    if (slots_.find(key) != slots_.end()) {
        // Duplicate FRAG1: treat as overlap and discard the whole slot.
        slots_.erase(key);
        return Status::Overlap;
    }
    const std::size_t payloadLength = length - kFragHeaderSize;
    ReassemblySlot slot;
    slot.datagramSize = key.datagramSize;
    slot.startedAtMs = nowMs;
    slot.buffer.assign(key.datagramSize, 0);
    slot.received.assign(key.datagramSize, false);
    slot.grid = payloadLength;
    slot.filled = 0;

    std::size_t offset = 0;
    if (!placeFragment(slot, data + kFragHeaderSize, payloadLength, true,
                       offset)) {
        return Status::Malformed;
    }

    if (slot.filled == slot.datagramSize) {
        output = std::move(slot.buffer);
        return Status::Ok;
    }
    slots_.emplace(key, std::move(slot));
    return Status::Incomplete;
}

Status Reassembler::handleFragn(const uint8_t* data, std::size_t length,
                                const ReasmKey& key, uint64_t nowMs,
                                Bytes& output) {
    (void)nowMs;
    auto it = slots_.find(key);
    if (it == slots_.end()) {
        return Status::Incomplete;  // FRAGN before FRAG1: nothing to anchor to.
    }
    ReassemblySlot& slot = it->second;
    const std::size_t payloadLength = length - kFragHeaderSize;
    std::size_t offset = 0;
    if (!placeFragment(slot, data + kFragHeaderSize, payloadLength, false,
                       offset)) {
        slots_.erase(it);
        return Status::Overlap;
    }
    if (slot.filled == slot.datagramSize) {
        output = std::move(slot.buffer);
        slots_.erase(key);
        return Status::Ok;
    }
    return Status::Incomplete;
}

Status Reassembler::process(const Bytes& frame, const LinkAddr& linkSrc,
                            const LinkAddr& linkDst, Bytes& output) {
    purgeExpired();
    if (frame.size() < kFragHeaderSize) {
        return Status::BadLength;
    }
    const uint8_t dispatch = frame[0] & 0xF8;
    if (dispatch != kFrag1Dispatch && dispatch != kFragnDispatch) {
        return Status::Malformed;
    }
    const uint16_t datagramSize = readSize(frame.data());
    if (datagramSize == 0) {
        return Status::Oversize;
    }
    const ReasmKey key{linkSrc, linkDst, readTag(frame.data()), datagramSize};
    const uint64_t now = clock_->nowMs();

    if (dispatch == kFrag1Dispatch) {
        if (frame.size() - kFragHeaderSize > datagramSize) {
            return Status::Oversize;
        }
        return handleFrag1(frame.data(), frame.size(), key, now, output);
    }
    if (frame.size() - kFragHeaderSize > datagramSize) {
        return Status::Oversize;
    }
    return handleFragn(frame.data(), frame.size(), key, now, output);
}

}  // namespace sixlowpan
