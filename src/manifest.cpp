#include "manifest_kernel/manifest.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

#include "manifest_kernel/crc32.hpp"
#include "manifest_kernel/error.hpp"

namespace mk {

namespace {

Bytes encode_file_header(std::uint64_t generation,
                         std::uint64_t sequence,
                         std::uint32_t frame_count) {
    Bytes header(kManifestHeaderSize, 0);
    std::memcpy(header.data(), kManifestMagic, sizeof(kManifestMagic));
    put_u32_at(header, 8, kManifestFormatVersion);
    put_u32_at(header, 12, kManifestHeaderSize);
    put_u64_at(header, 16, generation);
    put_u64_at(header, 24, sequence);
    put_u32_at(header, 32, frame_count);
    put_u32_at(header, 36, 0);
    put_u32_at(header, 40, crc32_ieee(header.data(), 40));
    return header;
}

bool read_file_header(std::span<const std::uint8_t> bytes, ManifestHeaderInfo& header) {
    if (bytes.size() < kManifestHeaderSize) return false;
    if (std::memcmp(bytes.data(), kManifestMagic, sizeof(kManifestMagic)) != 0) return false;
    if (load_u32_le(bytes.data() + 8) != kManifestFormatVersion) return false;
    if (load_u32_le(bytes.data() + 12) != kManifestHeaderSize) return false;
    const std::uint32_t stored_crc = load_u32_le(bytes.data() + 40);
    if (crc32_ieee(bytes.data(), 40) != stored_crc) return false;
    header.generation = load_u64_le(bytes.data() + 16);
    header.sequence = load_u64_le(bytes.data() + 24);
    header.frame_count = load_u32_le(bytes.data() + 32);
    return true;
}

bool encode_entry_payload(const ManifestEntry& entry, Bytes& payload) {
    if (entry.name.size() > std::numeric_limits<std::uint32_t>::max()) return false;
    append_u64_le(payload, entry.file_id);
    append_u32_le(payload, static_cast<std::uint32_t>(entry.name.size()));
    append_bytes(payload, entry.name.data(), entry.name.size());
    append_u64_le(payload, entry.size);
    append_u64_le(payload, entry.checksum);
    append_u32_le(payload, entry.level);
    append_u32_le(payload, entry.flags);
    return true;
}

bool decode_entry(ByteReader& reader, ManifestEntry& entry) {
    std::uint32_t name_length = 0;
    if (!reader.read_u64(entry.file_id)) return false;
    if (!reader.read_u32(name_length)) return false;
    if (!reader.read_string(name_length, entry.name)) return false;
    if (!reader.read_u64(entry.size)) return false;
    if (!reader.read_u64(entry.checksum)) return false;
    if (!reader.read_u32(entry.level)) return false;
    if (!reader.read_u32(entry.flags)) return false;
    return true;
}

Bytes encode_frame(FrameType type, std::uint64_t sequence, const Bytes& payload) {
    Bytes frame;
    frame.reserve(24 + payload.size());
    Bytes header(24, 0);
    put_u32_at(header, 0, static_cast<std::uint32_t>(type));
    put_u32_at(header, 4, static_cast<std::uint32_t>(payload.size()));
    put_u64_at(header, 8, sequence);
    put_u32_at(header, 16, crc32_ieee(payload));
    put_u32_at(header, 20, crc32_ieee(header.data(), 20));
    frame.insert(frame.end(), header.begin(), header.end());
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

struct ParsedFrame {
    FrameType type;
    std::uint64_t sequence;
    std::span<const std::uint8_t> payload;
    std::size_t raw_size;
};

bool parse_next_frame(std::span<const std::uint8_t> bytes,
                     std::size_t& offset,
                     ParsedFrame& frame,
                     bool& truncated_tail) {
    truncated_tail = false;
    if (offset >= bytes.size()) return false;
    if (bytes.size() - offset < 24) {
        truncated_tail = true;
        return false;
    }

    const std::uint8_t* header = bytes.data() + offset;
    const auto type = static_cast<FrameType>(load_u32_le(header + 0));
    const std::uint32_t payload_length = load_u32_le(header + 4);
    frame.sequence = load_u64_le(header + 8);
    const std::uint32_t expected_payload_crc = load_u32_le(header + 16);
    const std::uint32_t expected_header_crc = load_u32_le(header + 20);

    if (crc32_ieee(header, 20) != expected_header_crc) {
        throw checksum_error("manifest frame header CRC mismatch");
    }

    const std::size_t payload_offset = offset + 24;
    if (payload_length > bytes.size() - payload_offset) {
        truncated_tail = true;
        return false;
    }
    frame.payload = bytes.subspan(payload_offset, payload_length);
    if (crc32_ieee(frame.payload) != expected_payload_crc) {
        throw checksum_error("manifest frame payload CRC mismatch");
    }
    frame.type = type;
    frame.raw_size = 24 + payload_length;
    offset += frame.raw_size;
    return true;
}

void apply_frame_payload(ManifestState& state, const ParsedFrame& frame) {
    ByteReader reader(frame.payload);
    switch (frame.type) {
        case FrameType::Snapshot: {
            std::uint32_t entry_count = 0;
            if (!reader.read_u32(entry_count)) throw corrupt_error("truncated snapshot count");
            state.entries.clear();
            state.index_by_id.clear();
            for (std::uint32_t index = 0; index < entry_count; ++index) {
                ManifestEntry entry;
                if (!decode_entry(reader, entry)) throw corrupt_error("truncated snapshot entry");
                state.upsert(std::move(entry));
            }
            if (reader.remaining() != 0) throw corrupt_error("trailing bytes in snapshot frame");
            break;
        }
        case FrameType::AddEntry: {
            ManifestEntry entry;
            if (!decode_entry(reader, entry) || reader.remaining() != 0) {
                throw corrupt_error("invalid add-entry frame");
            }
            state.upsert(std::move(entry));
            break;
        }
        case FrameType::RemoveEntry: {
            std::uint64_t file_id = 0;
            std::uint32_t name_length = 0;
            std::string name;
            if (!reader.read_u64(file_id) || !reader.read_u32(name_length) ||
                !reader.read_string(name_length, name) || reader.remaining() != 0) {
                throw corrupt_error("invalid remove-entry frame");
            }
            state.remove(file_id, name);
            break;
        }
        default:
            throw corrupt_error("unknown manifest frame type");
    }
    state.sequence = std::max(state.sequence, frame.sequence);
}

}  // namespace

void ManifestState::upsert(ManifestEntry entry) {
    const std::uint64_t file_id = entry.file_id;
    auto existing = index_by_id.find(file_id);
    if (existing != index_by_id.end()) {
        entries[existing->second] = std::move(entry);
        return;
    }
    index_by_id.emplace(file_id, entries.size());
    entries.push_back(std::move(entry));
}

bool ManifestState::remove(std::uint64_t file_id, std::string_view name) {
    (void)name;
    auto existing = index_by_id.find(file_id);
    if (existing == index_by_id.end()) return false;

    const std::size_t index = existing->second;
    if (index + 1 < entries.size()) {
        entries[index] = std::move(entries.back());
        index_by_id[entries[index].file_id] = index;
    }
    entries.pop_back();
    index_by_id.erase(existing);
    return true;
}

const ManifestEntry* ManifestState::find(std::uint64_t file_id) const {
    auto existing = index_by_id.find(file_id);
    if (existing == index_by_id.end()) return nullptr;
    return &entries[existing->second];
}

std::vector<ManifestEntry> ManifestState::sorted_entries() const {
    std::vector<ManifestEntry> result = entries;
    std::sort(result.begin(), result.end(), [](const ManifestEntry& left, const ManifestEntry& right) {
        if (left.file_id != right.file_id) return left.file_id < right.file_id;
        return left.name < right.name;
    });
    return result;
}

std::string manifest_file_name(std::uint64_t generation) {
    return "manifest-" + std::to_string(generation);
}

Bytes ManifestCodec::encode_compact(const ManifestState& state) {
    const std::vector<ManifestEntry> sorted = state.sorted_entries();
    Bytes payload;
    payload.reserve(4 + sorted.size() * 48);
    append_u32_le(payload, static_cast<std::uint32_t>(sorted.size()));
    for (const ManifestEntry& entry : sorted) {
        if (!encode_entry_payload(entry, payload)) {
            throw ManifestError(ErrorCode::InvalidArgument, "manifest entry name is too long");
        }
    }

    Bytes result = encode_file_header(state.generation, state.sequence, 1);
    const Bytes snapshot_frame = encode_frame(FrameType::Snapshot, state.sequence, payload);
    result.insert(result.end(), snapshot_frame.begin(), snapshot_frame.end());
    return result;
}

Bytes ManifestCodec::encode_add(const ManifestEntry& entry, std::uint64_t sequence) {
    Bytes payload;
    if (!encode_entry_payload(entry, payload)) {
        throw ManifestError(ErrorCode::InvalidArgument, "manifest entry name is too long");
    }
    return encode_frame(FrameType::AddEntry, sequence, payload);
}

Bytes ManifestCodec::encode_remove(std::uint64_t file_id,
                                  std::string_view name,
                                  std::uint64_t sequence) {
    if (name.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw ManifestError(ErrorCode::InvalidArgument, "manifest remove name is too long");
    }
    Bytes payload;
    append_u64_le(payload, file_id);
    append_u32_le(payload, static_cast<std::uint32_t>(name.size()));
    append_bytes(payload, name.data(), name.size());
    return encode_frame(FrameType::RemoveEntry, sequence, payload);
}

ManifestCodec::DecodeResult ManifestCodec::decode(std::span<const std::uint8_t> bytes) {
    ManifestHeaderInfo header;
    if (!read_file_header(bytes, header)) {
        throw corrupt_error("invalid manifest file header or header CRC");
    }

    DecodeResult result;
    result.state.generation = header.generation;
    result.state.sequence = header.sequence;

    std::size_t offset = kManifestHeaderSize;
    while (offset < bytes.size()) {
        ParsedFrame frame{};
        bool truncated_tail = false;
        if (!parse_next_frame(bytes, offset, frame, truncated_tail)) {
            result.complete = false;
            result.truncated_tail = truncated_tail;
            break;
        }
        apply_frame_payload(result.state, frame);
        ++result.frame_count;
    }
    return result;
}

std::optional<ManifestHeaderInfo> ManifestCodec::peek_header(std::span<const std::uint8_t> bytes) {
    ManifestHeaderInfo header;
    if (!read_file_header(bytes, header)) return std::nullopt;
    return header;
}

std::vector<Bytes> ManifestCodec::extract_raw_frames_after(std::span<const std::uint8_t> bytes,
                                                           std::uint64_t after_sequence) {
    ManifestHeaderInfo header;
    if (!read_file_header(bytes, header)) throw corrupt_error("invalid manifest header for catch-up");

    std::vector<Bytes> frames;
    std::size_t offset = kManifestHeaderSize;
    while (offset < bytes.size()) {
        ParsedFrame frame{};
        bool truncated_tail = false;
        const std::size_t before = offset;
        if (!parse_next_frame(bytes, offset, frame, truncated_tail)) {
            if (truncated_tail) {
                throw corrupt_error("truncated manifest frame during concurrent catch-up");
            }
            break;
        }
        if (frame.sequence > after_sequence) {
            frames.emplace_back(bytes.begin() + before,
                                bytes.begin() + before + frame.raw_size);
        }
    }
    return frames;
}

bool ManifestCodec::is_manifest_file_name(std::string_view file_name, std::uint64_t* generation) {
    constexpr std::string_view prefix = "manifest-";
    if (!file_name.starts_with(prefix)) return false;
    const std::string_view digits = file_name.substr(prefix.size());
    if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [](char character) {
            return character >= '0' && character <= '9';
        })) {
        return false;
    }
    if (generation != nullptr) {
        *generation = 0;
        for (char character : digits) {
            *generation = (*generation * 10) + static_cast<std::uint64_t>(character - '0');
        }
    }
    return true;
}

}  // namespace mk
