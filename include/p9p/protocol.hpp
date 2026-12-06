#pragma once

#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <variant>

namespace p9p {

inline constexpr std::uint32_t kDefaultMsize = 8192;
inline constexpr std::uint32_t kMaxMsize = 1u << 20;
inline constexpr std::uint16_t kNoTag = 0xFFFFu;
inline constexpr std::uint32_t kNoFid = 0xFFFFFFFFu;
inline constexpr std::size_t kMaxWalk = 16;

inline constexpr std::uint8_t kQtdir = 0x80;
inline constexpr std::uint8_t kQtfile = 0x00;

inline constexpr std::uint32_t kOread = 0;
inline constexpr std::uint32_t kOwrite = 1;
inline constexpr std::uint32_t kOrdwr = 2;
inline constexpr std::uint32_t kOnoatime = 0x20;
inline constexpr std::uint32_t kOappend = 0x400;
inline constexpr std::uint32_t kOnonblock = 0x800;
inline constexpr std::uint32_t kOdsync = 0x1000;
inline constexpr std::uint32_t kOfsync = 0x101000;
inline constexpr std::uint32_t kOdirectory = 0x200000;

inline constexpr std::uint64_t kModeDir = 0040000ULL;
inline constexpr std::uint64_t kModePerm = 0777ULL;

inline constexpr std::uint64_t kStatMode = 0x00000001ULL;
inline constexpr std::uint64_t kStatNlink = 0x00000002ULL;
inline constexpr std::uint64_t kStatUid = 0x00000004ULL;
inline constexpr std::uint64_t kStatGid = 0x00000008ULL;
inline constexpr std::uint64_t kStatRdev = 0x00000010ULL;
inline constexpr std::uint64_t kStatAtime = 0x00000020ULL;
inline constexpr std::uint64_t kStatMtime = 0x00000040ULL;
inline constexpr std::uint64_t kStatCtime = 0x00000080ULL;
inline constexpr std::uint64_t kStatIno = 0x00000100ULL;
inline constexpr std::uint64_t kStatSize = 0x00000200ULL;
inline constexpr std::uint64_t kStatBlocks = 0x00000400ULL;

// Linux errno values used in Rlerror.
inline constexpr std::uint32_t kEperm = 1;
inline constexpr std::uint32_t kEnoent = 2;
inline constexpr std::uint32_t kEio = 5;
inline constexpr std::uint32_t kEbadf = 9;
inline constexpr std::uint32_t kEexist = 17;
inline constexpr std::uint32_t kEnotdir = 20;
inline constexpr std::uint32_t kEisdir = 21;
inline constexpr std::uint32_t kEinval = 22;
inline constexpr std::uint32_t kEnameTooLong = 36;

// Numeric 9P2000.L message type tags.
inline constexpr std::uint8_t tTversion = 100;
inline constexpr std::uint8_t tRversion = 101;
inline constexpr std::uint8_t tTattach = 12;
inline constexpr std::uint8_t tRattach = 13;
inline constexpr std::uint8_t tRlerror = 7;
inline constexpr std::uint8_t tTflush = 28;
inline constexpr std::uint8_t tRflush = 29;
inline constexpr std::uint8_t tTwalk = 20;
inline constexpr std::uint8_t tRwalk = 21;
inline constexpr std::uint8_t tTlopen = 52;
inline constexpr std::uint8_t tRlopen = 53;
inline constexpr std::uint8_t tTread = 9;
inline constexpr std::uint8_t tRread = 10;
inline constexpr std::uint8_t tTwrite = 18;
inline constexpr std::uint8_t tRwrite = 19;
inline constexpr std::uint8_t tTclunk = 24;
inline constexpr std::uint8_t tRclunk = 25;
inline constexpr std::uint8_t tTgetattr = 26;
inline constexpr std::uint8_t tRgetattr = 27;
inline constexpr std::uint8_t tTreaddir = 40;
inline constexpr std::uint8_t tRreaddir = 41;
inline constexpr std::uint8_t tTunlinkat = 54;
inline constexpr std::uint8_t tRunlinkat = 55;

struct Qid {
  std::uint8_t type = 0;
  std::uint32_t version = 0;
  std::uint64_t path = 0;
};

bool operator==(const Qid& lhs, const Qid& rhs);

struct VersionRequest {
  std::uint32_t msize = 0;
  std::string version;
};
struct VersionResponse {
  std::uint32_t msize = 0;
  std::string version;
};

struct AttachRequest {
  std::uint32_t fid = 0;
  std::uint32_t afid = kNoFid;
  std::string uname;
  std::string aname;
};
struct AttachResponse {
  Qid qid;
};

struct WalkRequest {
  std::uint32_t fid = 0;
  std::uint32_t newfid = 0;
  std::vector<std::string> names;
};
struct WalkResponse {
  std::vector<Qid> qids;
};

struct LopenRequest {
  std::uint32_t fid = 0;
  std::uint32_t flags = 0;
};
struct LopenResponse {
  Qid qid;
  std::uint32_t iounit = 0;
};

struct ReadRequest {
  std::uint32_t fid = 0;
  std::uint64_t offset = 0;
  std::uint32_t count = 0;
};
struct ReadResponse {
  std::vector<std::uint8_t> data;
};

struct WriteRequest {
  std::uint32_t fid = 0;
  std::uint64_t offset = 0;
  std::vector<std::uint8_t> data;
};
struct WriteResponse {
  std::uint32_t count = 0;
};

struct ClunkRequest {
  std::uint32_t fid = 0;
};

struct GetattrRequest {
  std::uint32_t fid = 0;
  std::uint64_t req_mask = 0;
};
struct Stat {
  std::uint64_t valid = 0;
  Qid qid;
  std::uint32_t mode = 0;
  std::uint32_t uid = 0;
  std::uint32_t gid = 0;
  std::uint64_t nlink = 0;
  std::uint64_t rdev = 0;
  std::uint64_t size = 0;
  std::uint64_t blk_size = 0;
  std::uint64_t blocks = 0;
  std::uint64_t atime_sec = 0;
  std::uint64_t atime_nsec = 0;
  std::uint64_t mtime_sec = 0;
  std::uint64_t mtime_nsec = 0;
  std::uint64_t ctime_sec = 0;
  std::uint64_t ctime_nsec = 0;
};
struct GetattrResponse {
  Stat stat;
};

struct ReaddirRequest {
  std::uint32_t fid = 0;
  std::uint64_t offset = 0;
  std::uint32_t count = 0;
};
struct DirEntry {
  Qid qid;
  std::uint64_t offset = 0;
  std::uint8_t entry_type = 0;
  std::string name;
};
struct ReaddirResponse {
  std::vector<DirEntry> entries;
};

struct FlushRequest {
  std::uint16_t oldtag = 0;
};

struct UnlinkatRequest {
  std::uint32_t dirfid = 0;
  std::string name;
  std::uint32_t flags = 0;
};

struct UnknownRequest {
  std::uint8_t type = 0;
};

using Request =
    std::variant<VersionRequest, AttachRequest, WalkRequest, LopenRequest,
                 ReadRequest, WriteRequest, ClunkRequest, GetattrRequest,
                 ReaddirRequest, FlushRequest, UnlinkatRequest, UnknownRequest>;

struct Frame {
  std::uint32_t size = 0;
  std::uint8_t type = 0;
  std::uint16_t tag = 0;
  Request request;
};

// Thrown on malformed wire data: truncated frames, truncated strings,
// trailing garbage, oversized frames, or unknown message types.
class ProtocolError : public std::exception {
 public:
  explicit ProtocolError(std::string message) : message_(std::move(message)) {}
  const char* what() const noexcept override { return message_.c_str(); }

 private:
  std::string message_;
};

// Little-endian bounded reader. Every access is bounds-checked.
class Reader {
 public:
  Reader(const std::uint8_t* data, std::size_t size)
      : data_(data), end_(size) {}
  explicit Reader(const std::vector<std::uint8_t>& buffer)
      : data_(buffer.data()), end_(buffer.size()) {}

  std::uint8_t read_u8();
  std::uint16_t read_u16();
  std::uint32_t read_u32();
  std::uint64_t read_u64();
  std::string read_string();
  Qid read_qid();
  void read_bytes(std::uint8_t* out, std::size_t count);

  std::size_t remaining() const { return end_ - pos_; }
  std::size_t position() const { return pos_; }
  void skip_remaining() { pos_ = end_; }
  void expect_end() const;

 private:
  void require(std::size_t count) const;
  const std::uint8_t* data_;
  std::size_t pos_ = 0;
  std::size_t end_;
};

// Little-endian bounded writer. Frames reserve their 7-byte header first and
// patch the total size in finish().
class Writer {
 public:
  explicit Writer(std::uint32_t msize = kMaxMsize) : msize_(msize) {}
  Writer(std::uint8_t type, std::uint16_t tag,
         std::uint32_t msize = kMaxMsize);

  void write_u8(std::uint8_t value);
  void write_u16(std::uint16_t value);
  void write_u32(std::uint32_t value);
  void write_u64(std::uint64_t value);
  void write_string(const std::string& value);
  void write_qid(const Qid& qid);
  void write_bytes(const std::uint8_t* data, std::size_t count);

  std::size_t size() const { return buffer_.size(); }
  const std::vector<std::uint8_t>& buffer() const { return buffer_; }
  std::vector<std::uint8_t> finish();

 private:
  void reserve(std::size_t count);
  std::vector<std::uint8_t> buffer_;
  std::uint32_t msize_;
};

// Full-frame decoders/encoders.
Frame decode_frame(const std::vector<std::uint8_t>& frame,
                   std::uint32_t msize);

std::vector<std::uint8_t> encode_version(const VersionRequest&,
                                         std::uint16_t tag);
std::vector<std::uint8_t> encode_attach(const AttachRequest&,
                                        std::uint16_t tag);
std::vector<std::uint8_t> encode_walk(const WalkRequest&, std::uint16_t tag);
std::vector<std::uint8_t> encode_lopen(const LopenRequest&,
                                       std::uint16_t tag);
std::vector<std::uint8_t> encode_read(const ReadRequest&, std::uint16_t tag);
std::vector<std::uint8_t> encode_write(const WriteRequest&,
                                       std::uint16_t tag);
std::vector<std::uint8_t> encode_clunk(const ClunkRequest&,
                                       std::uint16_t tag);
std::vector<std::uint8_t> encode_getattr(const GetattrRequest&,
                                         std::uint16_t tag);
std::vector<std::uint8_t> encode_readdir(const ReaddirRequest&,
                                         std::uint16_t tag);
std::vector<std::uint8_t> encode_flush(const FlushRequest&,
                                       std::uint16_t tag);
std::vector<std::uint8_t> encode_unlinkat(const UnlinkatRequest&,
                                          std::uint16_t tag);

// Response encoders (used by the engine and by tests/clients).
std::vector<std::uint8_t> encode_rversion(const VersionResponse&,
                                          std::uint16_t tag,
                                          std::uint32_t msize);
std::vector<std::uint8_t> encode_rattach(const AttachResponse&,
                                         std::uint16_t tag,
                                         std::uint32_t msize);
std::vector<std::uint8_t> encode_rwalk(const WalkResponse&, std::uint16_t tag,
                                       std::uint32_t msize);
std::vector<std::uint8_t> encode_rlopen(const LopenResponse&,
                                        std::uint16_t tag,
                                        std::uint32_t msize);
std::vector<std::uint8_t> encode_rread(const ReadResponse&, std::uint16_t tag,
                                       std::uint32_t msize);
std::vector<std::uint8_t> encode_rwrite(const WriteResponse&,
                                        std::uint16_t tag,
                                        std::uint32_t msize);
std::vector<std::uint8_t> encode_rclunk(std::uint16_t tag,
                                        std::uint32_t msize);
std::vector<std::uint8_t> encode_rgetattr(const GetattrResponse&,
                                          std::uint16_t tag,
                                          std::uint32_t msize);
std::vector<std::uint8_t> encode_rreaddir(const ReaddirResponse&,
                                          std::uint16_t tag,
                                          std::uint32_t msize);
std::vector<std::uint8_t> encode_rflush(std::uint16_t tag,
                                        std::uint32_t msize);
std::vector<std::uint8_t> encode_runlinkat(std::uint16_t tag,
                                           std::uint32_t msize);
std::vector<std::uint8_t> encode_rlerror(std::uint32_t errno_code,
                                         std::uint16_t tag,
                                         std::uint32_t msize);

// Embeddable 9P2000.L server engine backed by an in-memory directory tree.
// All methods are thread-safe; an internal mutex serializes Fid-table and
// node-tree mutations.
class Server {
 public:
  Server();
  ~Server();

  // Synchronous request entry point. Semantic failures are reported on the
  // wire as Rlerror; malformed frames raise ProtocolError so the embedding
  // gateway can tear the connection down.
  std::vector<std::uint8_t> process(
      const std::vector<std::uint8_t>& frame);

  // Convenience wrapper: returns std::nullopt instead of throwing when the
  // frame itself is malformed.
  std::optional<std::vector<std::uint8_t>> try_process(
      const std::vector<std::uint8_t>& frame);

  // Asynchronous request lifecycle for multiplexed transports. Typical use:
  //   begin_request(tag)        -> reject / register on receipt
  //   ... dispatch work, poll is_cancelled(token) ...
  //   end_request(tag)
  // begin_request returns false (Rlerror EINVAL semantics) when the tag is
  // already in flight.
  bool begin_request(std::uint16_t tag);
  void end_request(std::uint16_t tag);
  void end_request_locked(std::uint16_t tag);
  bool is_cancelled(std::uint64_t token) const;
  std::optional<std::uint64_t> request_token(std::uint16_t tag) const;

  // Test/embedding helpers for seeding the synthetic file system.
  void mkdir(const std::string& path, std::uint32_t mode = 0755u);
  void write_file(const std::string& path, const std::string& contents,
                  std::uint32_t mode = 0644u);
  std::size_t fid_count() const;
  std::uint32_t msize() const;

 private:
  struct Node;
  struct FidEntry;
  struct SemanticError;
  using NodePtr = std::shared_ptr<Node>;

  std::vector<std::uint8_t> handle_locked(const Frame& frame);
  std::vector<std::uint8_t> handle_version(const Frame&,
                                           const VersionRequest&);
  std::vector<std::uint8_t> handle_attach(const Frame&,
                                          const AttachRequest&);
  std::vector<std::uint8_t> handle_walk(const Frame&, const WalkRequest&);
  std::vector<std::uint8_t> handle_lopen(const Frame&, const LopenRequest&);
  std::vector<std::uint8_t> handle_read(const Frame&, const ReadRequest&);
  std::vector<std::uint8_t> handle_write(const Frame&, const WriteRequest&);
  std::vector<std::uint8_t> handle_getattr(const Frame&,
                                           const GetattrRequest&);
  std::vector<std::uint8_t> handle_readdir(const Frame&,
                                           const ReaddirRequest&);
  std::vector<std::uint8_t> handle_clunk(const Frame&, const ClunkRequest&);
  std::vector<std::uint8_t> handle_flush(const Frame&, const FlushRequest&);
  std::vector<std::uint8_t> handle_unlinkat(const Frame&,
                                            const UnlinkatRequest&);

  void reset_session_locked();
  NodePtr resolve_path_locked(const std::string& path) const;
  NodePtr resolve_child_locked(const NodePtr& dir,
                               const std::string& name) const;
  FidEntry* find_fid_locked(std::uint32_t fid);
  static bool has_flag(std::uint32_t flags, std::uint32_t bit);
  Qid qid_of(const Node& node) const;

  mutable std::mutex mutex_;
  mutable std::condition_variable cond_;
  std::unique_lock<std::mutex>* active_lock_ = nullptr;
  NodePtr root_;
  std::uint64_t next_path_ = 2;
  std::uint32_t msize_ = kDefaultMsize;
  bool attached_ = false;
  std::unique_ptr<std::map<std::uint32_t, FidEntry>> fids_;
  std::unique_ptr<std::map<std::uint16_t, std::uint64_t>> in_flight_;
  std::unique_ptr<std::map<std::uint64_t, bool>> cancelled_;
  std::uint64_t next_token_ = 1;
};

}  // namespace p9p
