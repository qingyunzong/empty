#include "p9p/protocol.hpp"

#include <cstring>

namespace p9p {

bool operator==(const Qid& lhs, const Qid& rhs) {
  return lhs.type == rhs.type && lhs.version == rhs.version &&
         lhs.path == rhs.path;
}

void Reader::require(std::size_t count) const {
  if (count > remaining()) {
    throw ProtocolError("truncated 9P message");
  }
}

std::uint8_t Reader::read_u8() {
  require(1);
  return data_[pos_++];
}

std::uint16_t Reader::read_u16() {
  require(2);
  std::uint16_t value = static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(data_[pos_]) |
      (static_cast<std::uint16_t>(data_[pos_ + 1]) << 8));
  pos_ += 2;
  return value;
}

std::uint32_t Reader::read_u32() {
  require(4);
  std::uint32_t value =
      static_cast<std::uint32_t>(data_[pos_]) |
      (static_cast<std::uint32_t>(data_[pos_ + 1]) << 8) |
      (static_cast<std::uint32_t>(data_[pos_ + 2]) << 16) |
      (static_cast<std::uint32_t>(data_[pos_ + 3]) << 24);
  pos_ += 4;
  return value;
}

std::uint64_t Reader::read_u64() {
  require(8);
  std::uint64_t value = 0;
  for (int shift = 0; shift < 64; shift += 8) {
    value |= static_cast<std::uint64_t>(data_[pos_++]) << shift;
  }
  return value;
}

std::string Reader::read_string() {
  std::uint16_t length = read_u16();
  require(length);
  for (std::size_t index = 0; index < length; ++index) {
    if (data_[pos_ + index] == 0) {
      throw ProtocolError("embedded NUL in 9P string");
    }
  }
  std::string value(reinterpret_cast<const char*>(data_ + pos_), length);
  pos_ += length;
  return value;
}

Qid Reader::read_qid() {
  Qid qid;
  qid.type = read_u8();
  qid.version = read_u32();
  qid.path = read_u64();
  return qid;
}

void Reader::read_bytes(std::uint8_t* out, std::size_t count) {
  require(count);
  if (count != 0) {
    std::memcpy(out, data_ + pos_, count);
  }
  pos_ += count;
}

void Reader::expect_end() const {
  if (pos_ != end_) {
    throw ProtocolError("trailing bytes in 9P message");
  }
}

void Writer::reserve(std::size_t count) {
  std::size_t needed = buffer_.size() + count;
  if (needed > msize_) {
    throw ProtocolError("9P response exceeds negotiated msize");
  }
  buffer_.reserve(needed);
}

Writer::Writer(std::uint8_t type, std::uint16_t tag, std::uint32_t msize)
    : msize_(msize) {
  reserve(7);
  buffer_.resize(7);
  buffer_[4] = type;
  buffer_[5] = static_cast<std::uint8_t>(tag & 0xFFu);
  buffer_[6] = static_cast<std::uint8_t>((tag >> 8) & 0xFFu);
}

void Writer::write_u8(std::uint8_t value) {
  reserve(1);
  buffer_.push_back(value);
}

void Writer::write_u16(std::uint16_t value) {
  reserve(2);
  buffer_.push_back(static_cast<std::uint8_t>(value & 0xFFu));
  buffer_.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}

void Writer::write_u32(std::uint32_t value) {
  reserve(4);
  for (int shift = 0; shift < 32; shift += 8) {
    buffer_.push_back(
        static_cast<std::uint8_t>((value >> shift) & 0xFFu));
  }
}

void Writer::write_u64(std::uint64_t value) {
  reserve(8);
  for (int shift = 0; shift < 64; shift += 8) {
    buffer_.push_back(
        static_cast<std::uint8_t>((value >> shift) & 0xFFu));
  }
}

void Writer::write_string(const std::string& value) {
  if (value.size() > 0xFFFFu) {
    throw ProtocolError("9P string too long");
  }
  write_u16(static_cast<std::uint16_t>(value.size()));
  write_bytes(reinterpret_cast<const std::uint8_t*>(value.data()),
              value.size());
}

void Writer::write_qid(const Qid& qid) {
  write_u8(qid.type);
  write_u32(qid.version);
  write_u64(qid.path);
}

void Writer::write_bytes(const std::uint8_t* data, std::size_t count) {
  reserve(count);
  buffer_.insert(buffer_.end(), data, data + count);
}

std::vector<std::uint8_t> Writer::finish() {
  std::uint32_t total = static_cast<std::uint32_t>(buffer_.size());
  for (int shift = 0; shift < 32; shift += 8) {
    buffer_[static_cast<std::size_t>(shift / 8)] =
        static_cast<std::uint8_t>((total >> shift) & 0xFFu);
  }
  return std::move(buffer_);
}

namespace {

Request decode_payload(std::uint8_t type, Reader& reader) {
  switch (type) {
    case tTversion: {
      VersionRequest request;
      request.msize = reader.read_u32();
      request.version = reader.read_string();
      return request;
    }
    case tTattach: {
      AttachRequest request;
      request.fid = reader.read_u32();
      request.afid = reader.read_u32();
      request.uname = reader.read_string();
      request.aname = reader.read_string();
      return request;
    }
    case tTwalk: {
      WalkRequest request;
      request.fid = reader.read_u32();
      request.newfid = reader.read_u32();
      std::uint16_t count = reader.read_u16();
      request.names.reserve(count);
      for (std::uint16_t index = 0; index < count; ++index) {
        request.names.push_back(reader.read_string());
      }
      return request;
    }
    case tTlopen: {
      LopenRequest request;
      request.fid = reader.read_u32();
      request.flags = reader.read_u32();
      return request;
    }
    case tTread: {
      ReadRequest request;
      request.fid = reader.read_u32();
      request.offset = reader.read_u64();
      request.count = reader.read_u32();
      return request;
    }
    case tTwrite: {
      WriteRequest request;
      request.fid = reader.read_u32();
      request.offset = reader.read_u64();
      std::uint32_t count = reader.read_u32();
      request.data.resize(count);
      reader.read_bytes(request.data.data(), count);
      return request;
    }
    case tTclunk: {
      ClunkRequest request;
      request.fid = reader.read_u32();
      return request;
    }
    case tTgetattr: {
      GetattrRequest request;
      request.fid = reader.read_u32();
      request.req_mask = reader.read_u64();
      return request;
    }
    case tTreaddir: {
      ReaddirRequest request;
      request.fid = reader.read_u32();
      request.offset = reader.read_u64();
      request.count = reader.read_u32();
      return request;
    }
    case tTflush: {
      FlushRequest request;
      request.oldtag = reader.read_u16();
      return request;
    }
    case tTunlinkat: {
      UnlinkatRequest request;
      request.dirfid = reader.read_u32();
      request.name = reader.read_string();
      request.flags = reader.read_u32();
      return request;
    }
    default:
      return UnknownRequest{type};
  }
}

}  // namespace

Frame decode_frame(const std::vector<std::uint8_t>& frame,
                   std::uint32_t msize) {
  if (frame.size() > msize) {
    throw ProtocolError("frame size exceeds negotiated msize");
  }
  if (frame.size() < 7) {
    throw ProtocolError("frame shorter than 7-byte 9P header");
  }
  Reader header(frame.data(), 4);
  std::uint32_t declared = header.read_u32();
  if (declared < 7) {
    throw ProtocolError("declared frame size smaller than 9P header");
  }
  if (declared != frame.size()) {
    throw ProtocolError("declared frame size does not match received bytes");
  }
  Frame result;
  result.size = declared;
  result.type = frame[4];
  result.tag = static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(frame[5]) |
      (static_cast<std::uint16_t>(frame[6]) << 8));
  Reader payload(frame.data() + 7, frame.size() - 7);
  result.request = decode_payload(result.type, payload);
  if (std::holds_alternative<UnknownRequest>(result.request)) {
    // Unknown / response-only frames: validate framing but skip payload.
    payload.skip_remaining();
  }
  payload.expect_end();
  return result;
}

std::vector<std::uint8_t> encode_version(const VersionRequest& request,
                                         std::uint16_t tag) {
  Writer writer(tTversion, tag);
  writer.write_u32(request.msize);
  writer.write_string(request.version);
  return writer.finish();
}

std::vector<std::uint8_t> encode_attach(const AttachRequest& request,
                                        std::uint16_t tag) {
  Writer writer(tTattach, tag);
  writer.write_u32(request.fid);
  writer.write_u32(request.afid);
  writer.write_string(request.uname);
  writer.write_string(request.aname);
  return writer.finish();
}

std::vector<std::uint8_t> encode_walk(const WalkRequest& request,
                                      std::uint16_t tag) {
  Writer writer(tTwalk, tag);
  writer.write_u32(request.fid);
  writer.write_u32(request.newfid);
  if (request.names.size() > kMaxWalk) {
    throw ProtocolError("Twalk carries more than 16 path elements");
  }
  writer.write_u16(static_cast<std::uint16_t>(request.names.size()));
  for (const std::string& name : request.names) {
    writer.write_string(name);
  }
  return writer.finish();
}

std::vector<std::uint8_t> encode_lopen(const LopenRequest& request,
                                       std::uint16_t tag) {
  Writer writer(tTlopen, tag);
  writer.write_u32(request.fid);
  writer.write_u32(request.flags);
  return writer.finish();
}

std::vector<std::uint8_t> encode_read(const ReadRequest& request,
                                      std::uint16_t tag) {
  Writer writer(tTread, tag);
  writer.write_u32(request.fid);
  writer.write_u64(request.offset);
  writer.write_u32(request.count);
  return writer.finish();
}

std::vector<std::uint8_t> encode_write(const WriteRequest& request,
                                       std::uint16_t tag) {
  Writer writer(tTwrite, tag);
  writer.write_u32(request.fid);
  writer.write_u64(request.offset);
  writer.write_u32(static_cast<std::uint32_t>(request.data.size()));
  writer.write_bytes(request.data.data(), request.data.size());
  return writer.finish();
}

std::vector<std::uint8_t> encode_clunk(const ClunkRequest& request,
                                       std::uint16_t tag) {
  Writer writer(tTclunk, tag);
  writer.write_u32(request.fid);
  return writer.finish();
}

std::vector<std::uint8_t> encode_getattr(const GetattrRequest& request,
                                         std::uint16_t tag) {
  Writer writer(tTgetattr, tag);
  writer.write_u32(request.fid);
  writer.write_u64(request.req_mask);
  return writer.finish();
}

std::vector<std::uint8_t> encode_readdir(const ReaddirRequest& request,
                                         std::uint16_t tag) {
  Writer writer(tTreaddir, tag);
  writer.write_u32(request.fid);
  writer.write_u64(request.offset);
  writer.write_u32(request.count);
  return writer.finish();
}

std::vector<std::uint8_t> encode_flush(const FlushRequest& request,
                                       std::uint16_t tag) {
  Writer writer(tTflush, tag);
  writer.write_u16(request.oldtag);
  return writer.finish();
}

std::vector<std::uint8_t> encode_unlinkat(const UnlinkatRequest& request,
                                          std::uint16_t tag) {
  Writer writer(tTunlinkat, tag);
  writer.write_u32(request.dirfid);
  writer.write_string(request.name);
  writer.write_u32(request.flags);
  return writer.finish();
}

std::vector<std::uint8_t> encode_rversion(const VersionResponse& response,
                                          std::uint16_t tag,
                                          std::uint32_t msize) {
  Writer writer(tRversion, tag, msize);
  writer.write_u32(response.msize);
  writer.write_string(response.version);
  return writer.finish();
}

std::vector<std::uint8_t> encode_rattach(const AttachResponse& response,
                                         std::uint16_t tag,
                                         std::uint32_t msize) {
  Writer writer(tRattach, tag, msize);
  writer.write_qid(response.qid);
  return writer.finish();
}

std::vector<std::uint8_t> encode_rwalk(const WalkResponse& response,
                                       std::uint16_t tag,
                                       std::uint32_t msize) {
  Writer writer(tRwalk, tag, msize);
  writer.write_u16(static_cast<std::uint16_t>(response.qids.size()));
  for (const Qid& qid : response.qids) {
    writer.write_qid(qid);
  }
  return writer.finish();
}

std::vector<std::uint8_t> encode_rlopen(const LopenResponse& response,
                                        std::uint16_t tag,
                                        std::uint32_t msize) {
  Writer writer(tRlopen, tag, msize);
  writer.write_qid(response.qid);
  writer.write_u32(response.iounit);
  return writer.finish();
}

std::vector<std::uint8_t> encode_rread(const ReadResponse& response,
                                       std::uint16_t tag,
                                       std::uint32_t msize) {
  Writer writer(tRread, tag, msize);
  writer.write_u32(static_cast<std::uint32_t>(response.data.size()));
  writer.write_bytes(response.data.data(), response.data.size());
  return writer.finish();
}

std::vector<std::uint8_t> encode_rwrite(const WriteResponse& response,
                                        std::uint16_t tag,
                                        std::uint32_t msize) {
  Writer writer(tRwrite, tag, msize);
  writer.write_u32(response.count);
  return writer.finish();
}

std::vector<std::uint8_t> encode_rclunk(std::uint16_t tag,
                                        std::uint32_t msize) {
  Writer writer(tRclunk, tag, msize);
  return writer.finish();
}

std::vector<std::uint8_t> encode_rgetattr(const GetattrResponse& response,
                                          std::uint16_t tag,
                                          std::uint32_t msize) {
  const Stat& stat = response.stat;
  Writer writer(tRgetattr, tag, msize);
  writer.write_u64(stat.valid);
  writer.write_qid(stat.qid);
  writer.write_u32(stat.mode);
  writer.write_u32(stat.uid);
  writer.write_u32(stat.gid);
  writer.write_u64(stat.nlink);
  writer.write_u64(stat.rdev);
  writer.write_u64(stat.size);
  writer.write_u64(stat.blk_size);
  writer.write_u64(stat.blocks);
  writer.write_u64(stat.atime_sec);
  writer.write_u64(stat.atime_nsec);
  writer.write_u64(stat.mtime_sec);
  writer.write_u64(stat.mtime_nsec);
  writer.write_u64(stat.ctime_sec);
  writer.write_u64(stat.ctime_nsec);
  return writer.finish();
}

std::vector<std::uint8_t> encode_rreaddir(const ReaddirResponse& response,
                                          std::uint16_t tag,
                                          std::uint32_t msize) {
  Writer writer(tRreaddir, tag, msize);
  for (const DirEntry& entry : response.entries) {
    writer.write_qid(entry.qid);
    writer.write_u64(entry.offset);
    writer.write_u8(entry.entry_type);
    writer.write_string(entry.name);
  }
  return writer.finish();
}

std::vector<std::uint8_t> encode_rflush(std::uint16_t tag,
                                        std::uint32_t msize) {
  Writer writer(tRflush, tag, msize);
  return writer.finish();
}

std::vector<std::uint8_t> encode_runlinkat(std::uint16_t tag,
                                           std::uint32_t msize) {
  Writer writer(tRunlinkat, tag, msize);
  return writer.finish();
}

std::vector<std::uint8_t> encode_rlerror(std::uint32_t errno_code,
                                         std::uint16_t tag,
                                         std::uint32_t msize) {
  Writer writer(tRlerror, tag, msize);
  writer.write_u32(errno_code);
  return writer.finish();
}

}  // namespace p9p
