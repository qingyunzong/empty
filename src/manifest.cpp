#include "manifest.hpp"

#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>

namespace segdir::detail {

namespace {
constexpr uint32_t kManifestMagic = 0x314e4453u; // "SDN1"

void writeSegment(Writer& w, const ManifestSegment& s) {
    w.u64(s.info.id);
    w.str(s.info.name);
    w.u64(s.info.doc_count);
    w.bytes(std::span<const uint8_t>(s.info.payload));
    w.u32(static_cast<uint32_t>(s.info.files.size()));
    for (const auto& f : s.info.files) w.str(f);
    w.bytes(std::span<const uint8_t>(s.bitmap));
    w.u64(s.deleted_count);
}

ManifestSegment readSegment(Reader& r) {
    ManifestSegment s;
    s.info.id = r.u64();
    s.info.name = std::string(r.str());
    s.info.doc_count = r.u64();
    {
        auto payload = r.bytes();
        s.info.payload.assign(payload.begin(), payload.end());
    }
    const uint32_t nfiles = r.u32();
    s.info.files.reserve(nfiles);
    for (uint32_t i = 0; i < nfiles; ++i)
        s.info.files.emplace_back(r.str());
    {
        auto bitmap = r.bytes();
        s.bitmap.assign(bitmap.begin(), bitmap.end());
    }
    s.deleted_count = r.u64();
    return s;
}
} // namespace

std::vector<uint8_t> encodeManifest(const Manifest& m) {
    Writer body;
    body.u32(kManifestMagic);
    body.u32(m.version);
    body.u64(m.generation);
    body.u64(m.base_wal_seq);
    body.u64(m.next_segment_id);
    body.u64(m.next_lsn);
    body.u32(static_cast<uint32_t>(m.segments.size()));
    for (const auto& s : m.segments) writeSegment(body, s);

    Writer out;
    out.u32(kManifestMagic);
    out.u32(kFormatVersion);
    out.u32(crc32c(body.data()));
    out.bytes(body.data());
    return out.take();
}

Manifest decodeManifest(std::span<const uint8_t> raw) {
    Reader top(raw);
    const uint32_t magic = top.u32();
    if (magic != kManifestMagic)
        throw Error(std::make_error_code(std::errc::protocol_error),
                    "bad manifest magic");
    const uint32_t version = top.u32();
    if (version != kFormatVersion)
        throw Error(std::make_error_code(std::errc::protocol_error),
                    "unsupported manifest version");
    const uint32_t crc = top.u32();
    const auto body = top.bytes();
    if (crc32c(body) != crc)
        throw Error(std::make_error_code(std::errc::protocol_error),
                    "manifest checksum mismatch");

    Reader r(body);
    if (r.u32() != kManifestMagic)
        throw Error(std::make_error_code(std::errc::protocol_error),
                    "bad manifest body magic");
    Manifest m;
    m.version = r.u32();
    m.generation = r.u64();
    m.base_wal_seq = r.u64();
    m.next_segment_id = r.u64();
    m.next_lsn = r.u64();
    const uint32_t nseg = r.u32();
    m.segments.reserve(nseg);
    for (uint32_t i = 0; i < nseg; ++i)
        m.segments.push_back(readSegment(r));
    if (r.remaining() != 0)
        throw Error(std::make_error_code(std::errc::protocol_error),
                    "trailing manifest bytes");
    return m;
}

std::string manifestFileName(uint64_t generation) {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "manifest-%020llu",
                  static_cast<unsigned long long>(generation));
    return buf;
}

uint64_t findLatestManifest(const std::string& dir) {
    uint64_t best = 0;
    for (const auto& name : listFiles(dir)) {
        if (name.rfind(kManifestPrefix, 0) != 0) continue;
        const uint64_t gen = std::stoull(name.substr(kManifestPrefix.size()));
        // Probe validity: the newest file might be a torn rename target.
        try {
            (void)decodeManifest(readWholeFile(joinPath(dir, name)));
        } catch (const Error&) {
            continue;
        }
        best = std::max(best, gen);
    }
    return best;
}

void writeManifestAtomic(const std::string& dir, const Manifest& m,
                         bool sync_directory) {
    const std::string final_name = manifestFileName(m.generation);
    const std::string final_path = joinPath(dir, final_name);
    const std::string tmp_path =
        joinPath(dir, final_name + std::string(kTmpSuffix));

    const int fd = createExclusive(tmp_path);
    try {
        const auto bytes = encodeManifest(m);
        writeAll(fd, bytes);
        if (::fsync(fd) != 0)
            throw Error(std::error_code(errno, std::generic_category()),
                        "fsync manifest failed");
        ::close(fd);
    } catch (...) {
        ::close(fd);
        throw;
    }
    durableRename(tmp_path, final_path, dir, sync_directory);
}

} // namespace segdir::detail
