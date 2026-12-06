#include "p9p/protocol.hpp"

#include <atomic>
#include <chrono>
#include <set>
#include <sstream>
#include <thread>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                  \
  do {                                                                    \
    ++g_checks;                                                           \
    if (!(condition)) {                                                   \
      ++g_failures;                                                       \
      std::ostringstream stream;                                          \
      stream << __FILE__ << ':' << __LINE__ << " CHECK failed: "          \
             << #condition;                                               \
      throw std::runtime_error(stream.str());                             \
    }                                                                     \
  } while (0)

#define CHECK_THROWS_PROTO(expression)                                    \
  do {                                                                    \
    ++g_checks;                                                           \
    bool caught = false;                                                  \
    try {                                                                 \
      (expression);                                                       \
    } catch (const p9p::ProtocolError&) {                                 \
      caught = true;                                                      \
    }                                                                     \
    if (!caught) {                                                        \
      ++g_failures;                                                       \
      std::ostringstream stream;                                          \
      stream << __FILE__ << ':' << __LINE__                               \
             << " expected ProtocolError: " << #expression;               \
      throw std::runtime_error(stream.str());                             \
    }                                                                     \
  } while (0)

p9p::Reader payload_reader(const std::vector<std::uint8_t>& frame) {
  return p9p::Reader(frame.data() + 7, frame.size() - 7);
}

std::uint8_t frame_type(const std::vector<std::uint8_t>& frame) {
  return frame[4];
}

std::uint32_t parse_error(const std::vector<std::uint8_t>& frame) {
  CHECK(frame_type(frame) == p9p::tRlerror);
  auto reader = payload_reader(frame);
  return reader.read_u32();
}

std::vector<p9p::Qid> parse_rwalk(
    const std::vector<std::uint8_t>& frame) {
  CHECK(frame_type(frame) == p9p::tRwalk);
  auto reader = payload_reader(frame);
  std::uint16_t count = reader.read_u16();
  std::vector<p9p::Qid> qids;
  for (std::uint16_t index = 0; index < count; ++index) {
    qids.push_back(reader.read_qid());
  }
  reader.expect_end();
  return qids;
}

std::vector<std::uint8_t> parse_rread(
    const std::vector<std::uint8_t>& frame) {
  CHECK(frame_type(frame) == p9p::tRread);
  auto reader = payload_reader(frame);
  std::uint32_t count = reader.read_u32();
  std::vector<std::uint8_t> data(count);
  reader.read_bytes(data.data(), count);
  reader.expect_end();
  return data;
}

std::vector<p9p::DirEntry> parse_readdir(
    const std::vector<std::uint8_t>& frame) {
  CHECK(frame_type(frame) == p9p::tRreaddir);
  auto reader = payload_reader(frame);
  std::vector<p9p::DirEntry> entries;
  while (reader.remaining() != 0) {
    p9p::DirEntry entry;
    entry.qid = reader.read_qid();
    entry.offset = reader.read_u64();
    entry.entry_type = reader.read_u8();
    entry.name = reader.read_string();
    entries.push_back(std::move(entry));
  }
  return entries;
}

void connect_server(p9p::Server& server) {
  p9p::VersionRequest version;
  version.msize = 4096;
  version.version = "9P2000.L";
  auto response = server.process(p9p::encode_version(version, p9p::kNoTag));
  CHECK(frame_type(response) == p9p::tRversion);
  CHECK(server.msize() == 4096);

  p9p::AttachRequest attach;
  attach.fid = 1;
  response = server.process(p9p::encode_attach(attach, 100));
  CHECK(frame_type(response) == p9p::tRattach);
  CHECK(server.fid_count() == 1);
}


void test_partial_walk_failure() {
  p9p::Server server;
  connect_server(server);
  server.mkdir("a/b/c", 0755u);

  p9p::WalkRequest walk;
  walk.fid = 1;
  walk.newfid = 2;
  walk.names = {"a", "b", "c", "missing", "e"};
  auto response = server.process(p9p::encode_walk(walk, 101));
  auto qids = parse_rwalk(response);
  CHECK(qids.size() == 3);
  CHECK(qids[0].type == p9p::kQtdir);
  // Partial success must not create newfid.
  CHECK(server.fid_count() == 1);

  p9p::ClunkRequest clunk;
  clunk.fid = 2;
  CHECK(parse_error(server.process(p9p::encode_clunk(clunk, 102))) ==
        p9p::kEbadf);

  // A fully successful walk creates the new fid.
  walk.newfid = 3;
  walk.names = {"a", "b", "c"};
  response = server.process(p9p::encode_walk(walk, 103));
  CHECK(parse_rwalk(response).size() == 3);
  CHECK(server.fid_count() == 2);
}

void test_in_place_walk_rollback() {
  p9p::Server server;
  connect_server(server);
  server.mkdir("dir/sub", 0755u);

  // Failing in-place walk leaves fid 1 anchored at the root.
  p9p::WalkRequest walk;
  walk.fid = 1;
  walk.newfid = 1;
  walk.names = {"dir", "sub", "ghost"};
  CHECK(parse_error(server.process(p9p::encode_walk(walk, 110))) ==
        p9p::kEnoent);
  CHECK(server.fid_count() == 1);

  // The original fid still walks successfully from the root.
  walk.names = {"dir"};
  auto response = server.process(p9p::encode_walk(walk, 111));
  CHECK(parse_rwalk(response).size() == 1);

  // Full in-place replacement moves the fid; an empty clone walk is legal.
  p9p::WalkRequest clone;
  clone.fid = 1;
  clone.newfid = 2;
  response = server.process(p9p::encode_walk(clone, 112));
  CHECK(parse_rwalk(response).empty());
  CHECK(server.fid_count() == 2);
}

void test_walk_on_open_fid() {
  p9p::Server server;
  connect_server(server);
  server.mkdir("dir", 0755u);

  p9p::LopenRequest lopen;
  lopen.fid = 1;
  lopen.flags = p9p::kOdirectory;
  auto response = server.process(p9p::encode_lopen(lopen, 120));
  CHECK(frame_type(response) == p9p::tRlopen);

  p9p::WalkRequest walk;
  walk.fid = 1;
  walk.newfid = 2;
  walk.names = {"dir"};
  CHECK(parse_error(server.process(p9p::encode_walk(walk, 121))) ==
        p9p::kEinval);
}

void test_msize_and_truncation() {
  p9p::Server server;
  connect_server(server);  // negotiated msize 4096

  // An oversized wire frame is rejected at the codec boundary.
  p9p::VersionRequest oversized;
  oversized.msize = 4096;
  oversized.version = "9P2000.L";
  auto frame = p9p::encode_version(oversized, p9p::kNoTag);
  frame.resize(4097, 0);
  CHECK_THROWS_PROTO(server.process(frame));
  CHECK(server.try_process(frame).has_value() == false);

  // A frame whose declared size disagrees with the bytes received fails.
  auto good = p9p::encode_version(oversized, p9p::kNoTag);
  good.push_back(0);
  CHECK_THROWS_PROTO(p9p::decode_frame(good, 8192));

  // Truncated header.
  std::vector<std::uint8_t> tiny = {1, 2, 3};
  CHECK_THROWS_PROTO(p9p::decode_frame(tiny, 8192));

  // A string whose 2-byte length runs past the frame is a truncation.
  p9p::AttachRequest attach;
  attach.fid = 1;
  auto bad_attach = p9p::encode_attach(attach, 130);
  bad_attach.resize(bad_attach.size() - 1);
  CHECK_THROWS_PROTO(p9p::decode_frame(bad_attach, 4096));

  // Trailing bytes are not silently ignored.
  auto extra = p9p::encode_attach(attach, 131);
  extra.push_back(0xAB);
  CHECK_THROWS_PROTO(p9p::decode_frame(extra, 4096));
}

void test_tag_reuse() {
  p9p::Server server;
  connect_server(server);

  CHECK(server.begin_request(777));
  CHECK(!server.begin_request(777));

  p9p::AttachRequest attach;
  attach.fid = 2;
  // Tag 777 is still in flight, so reuse is rejected with Rlerror EINVAL.
  auto response = server.process(p9p::encode_attach(attach, 777));
  CHECK(parse_error(response) == p9p::kEinval);
  CHECK(server.fid_count() == 1);

  server.end_request(777);
  response = server.process(p9p::encode_attach(attach, 777));
  CHECK(frame_type(response) == p9p::tRattach);
}

void test_version_resets_fids() {
  p9p::Server server;
  connect_server(server);
  server.mkdir("x", 0755u);
  p9p::WalkRequest walk;
  walk.fid = 1;
  walk.newfid = 9;
  walk.names = {"x"};
  CHECK(frame_type(server.process(p9p::encode_walk(walk, 140))) ==
        p9p::tRwalk);
  CHECK(server.fid_count() == 2);

  p9p::VersionRequest version;
  version.msize = 2048;
  version.version = "9P2000.L";
  auto response =
      server.process(p9p::encode_version(version, p9p::kNoTag));
  CHECK(frame_type(response) == p9p::tRversion);
  CHECK(server.fid_count() == 0);
  CHECK(server.msize() == 2048);

  // Old fid references are now invalid.
  p9p::ClunkRequest clunk;
  clunk.fid = 1;
  CHECK(parse_error(server.process(p9p::encode_clunk(clunk, 141))) ==
        p9p::kEbadf);
}

void test_readdir_pagination() {
  p9p::Server server;
  connect_server(server);
  constexpr int kEntryCount = 120;
  for (int index = 0; index < kEntryCount; ++index) {
    std::ostringstream name;
    name << "entry-" << index;
    server.write_file(name.str(), "payload", 0644u);
  }

  p9p::LopenRequest lopen;
  lopen.fid = 1;
  lopen.flags = p9p::kOdirectory;
  CHECK(frame_type(server.process(p9p::encode_lopen(lopen, 150))) ==
        p9p::tRlopen);

  std::set<std::string> seen;
  std::uint64_t offset = 0;
  int pages = 0;
  for (;;) {
    p9p::ReaddirRequest request;
    request.fid = 1;
    request.offset = offset;
    request.count = 64;  // tiny pages force multi-page traversal
    auto frame = server.process(p9p::encode_readdir(request, 151));
    CHECK(frame.size() <= 7u + request.count);
    auto entries = parse_readdir(frame);
    if (entries.empty()) {
      break;
    }
    ++pages;
    for (const auto& entry : entries) {
      CHECK(seen.insert(entry.name).second);
      CHECK(entry.offset > offset);
      offset = entry.offset;
    }
  }
  CHECK(pages > 3);
  CHECK(seen.size() == static_cast<std::size_t>(kEntryCount));

  // Reading past the end returns an empty page, not an error.
  p9p::ReaddirRequest request;
  request.fid = 1;
  request.offset = kEntryCount;
  request.count = 4096;
  auto frame = server.process(p9p::encode_readdir(request, 152));
  CHECK(parse_readdir(frame).empty());
}

void test_flush_barrier() {
  p9p::Server server;
  connect_server(server);
  CHECK(server.begin_request(900));
  auto token = server.request_token(900);
  CHECK(token.has_value());

  std::atomic<bool> flush_returned{false};
  std::thread flusher([&]() {
    p9p::FlushRequest flush;
    flush.oldtag = 900;
    auto response = server.process(p9p::encode_flush(flush, 901));
    CHECK(frame_type(response) == p9p::tRflush);
    flush_returned = true;
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(!flush_returned.load());
  CHECK(server.is_cancelled(*token));

  server.end_request(900);
  flusher.join();
  CHECK(flush_returned.load());

  // Flushing an unknown/completed tag returns immediately.
  p9p::FlushRequest flush;
  flush.oldtag = 900;
  auto response = server.process(p9p::encode_flush(flush, 902));
  CHECK(frame_type(response) == p9p::tRflush);
}

void test_unlink_keeps_open_fid_usable() {
  p9p::Server server;
  connect_server(server);
  server.write_file("data.txt", "hello world", 0644u);

  p9p::WalkRequest walk;
  walk.fid = 1;
  walk.newfid = 3;
  walk.names = {"data.txt"};
  CHECK(frame_type(server.process(p9p::encode_walk(walk, 160))) ==
        p9p::tRwalk);

  p9p::LopenRequest lopen;
  lopen.fid = 3;
  lopen.flags = p9p::kOrdwr;
  CHECK(frame_type(server.process(p9p::encode_lopen(lopen, 161))) ==
        p9p::tRlopen);

  p9p::UnlinkatRequest unlink;
  unlink.dirfid = 1;
  unlink.name = "data.txt";
  unlink.flags = 0;
  CHECK(frame_type(server.process(p9p::encode_unlinkat(unlink, 162))) ==
        p9p::tRunlinkat);

  // The name is gone from the directory ...
  p9p::WalkRequest again;
  again.fid = 1;
  again.newfid = 4;
  again.names = {"data.txt"};
  CHECK(parse_error(server.process(p9p::encode_walk(again, 163))) ==
        p9p::kEnoent);
  // ... but the open fid keeps full read/write access until clunk.
  p9p::ReadRequest read;
  read.fid = 3;
  read.offset = 0;
  read.count = 11;
  auto data = parse_rread(server.process(p9p::encode_read(read, 164)));
  CHECK(std::string(data.begin(), data.end()) == "hello world");

  p9p::WriteRequest write;
  write.fid = 3;
  write.offset = 6;
  write.data = {'t', 'h', 'e', 'r', 'e'};
  auto response = server.process(p9p::encode_write(write, 165));
  CHECK(frame_type(response) == p9p::tRwrite);

  read.offset = 0;
  data = parse_rread(server.process(p9p::encode_read(read, 166)));
  CHECK(std::string(data.begin(), data.end()) == "hello there");

  p9p::ClunkRequest clunk;
  clunk.fid = 3;
  CHECK(frame_type(server.process(p9p::encode_clunk(clunk, 167))) ==
        p9p::tRclunk);
  CHECK(parse_error(server.process(p9p::encode_clunk(clunk, 168))) ==
        p9p::kEbadf);
}

void test_root_escape_and_permissions() {
  p9p::Server server;
  connect_server(server);
  server.mkdir("dir", 0755u);

  // ".." at the root resolves back to the root: no escape above export.
  p9p::WalkRequest walk;
  walk.fid = 1;
  walk.newfid = 5;
  walk.names = {"..", "..", ".."};
  auto qids = parse_rwalk(server.process(p9p::encode_walk(walk, 170)));
  CHECK(qids.size() == 3);
  for (const auto& qid : qids) {
    CHECK(qid.path == 1);
  }

  // Read-only file rejects write-mode opens and accepts read-mode opens.
  server.write_file("ro.txt", "secret", 0444u);
  walk.fid = 1;
  walk.newfid = 6;
  walk.names = {"ro.txt"};
  CHECK(frame_type(server.process(p9p::encode_walk(walk, 171))) ==
        p9p::tRwalk);
  p9p::LopenRequest lopen;
  lopen.fid = 6;
  lopen.flags = p9p::kOwrite;
  CHECK(parse_error(server.process(p9p::encode_lopen(lopen, 172))) ==
        p9p::kEperm);
  lopen.flags = p9p::kOread;
  CHECK(frame_type(server.process(p9p::encode_lopen(lopen, 173))) ==
        p9p::tRlopen);
}

void test_extra_edges() {
  // Unknown protocol version is negotiated down to "unknown".
  p9p::Server version_server;
  p9p::VersionRequest first;
  first.msize = 4096;
  first.version = "9P2000.L";
  version_server.process(p9p::encode_version(first, p9p::kNoTag));
  p9p::VersionRequest bad_version;
  bad_version.msize = 4096;
  bad_version.version = "9P2000";
  auto response =
      version_server.process(
          p9p::encode_version(bad_version, p9p::kNoTag));
  CHECK(frame_type(response) == p9p::tRversion);
  auto reader = payload_reader(response);
  CHECK(reader.read_u32() == 4096);
  CHECK(reader.read_string() == "unknown");

  // Multi-hop ".." can never climb above the exported root.
  p9p::Server server;
  connect_server(server);
  server.mkdir("a/b", 0755u);
  p9p::WalkRequest down;
  down.fid = 1;
  down.newfid = 7;
  down.names = {"a", "b"};
  CHECK(frame_type(server.process(p9p::encode_walk(down, 180))) ==
        p9p::tRwalk);
  p9p::WalkRequest up;
  up.fid = 7;
  up.newfid = 8;
  up.names = {"..", "..", "..", "a"};
  auto qids = parse_rwalk(server.process(p9p::encode_walk(up, 181)));
  CHECK(qids.size() == 4);
  CHECK(qids[2].path == 1);

  // Zero-length write succeeds and reports zero bytes.
  server.write_file("z.txt", "", 0644u);
  p9p::WalkRequest to_file;
  to_file.fid = 1;
  to_file.newfid = 9;
  to_file.names = {"z.txt"};
  CHECK(frame_type(server.process(p9p::encode_walk(to_file, 182))) ==
        p9p::tRwalk);
  p9p::LopenRequest lopen;
  lopen.fid = 9;
  lopen.flags = p9p::kOwrite;
  CHECK(frame_type(server.process(p9p::encode_lopen(lopen, 183))) ==
        p9p::tRlopen);
  p9p::WriteRequest write;
  write.fid = 9;
  write.offset = 0;
  response = server.process(p9p::encode_write(write, 184));
  CHECK(frame_type(response) == p9p::tRwrite);
  auto write_reader = payload_reader(response);
  CHECK(write_reader.read_u32() == 0);
}

void test_codec_roundtrip() {
  p9p::WalkRequest walk;
  walk.fid = 7;
  walk.newfid = 8;
  walk.names = {"alpha", "beta"};
  auto frame = p9p::encode_walk(walk, 42);
  auto decoded = p9p::decode_frame(frame, 4096);
  CHECK(decoded.size == frame.size());
  CHECK(decoded.type == p9p::tTwalk);
  CHECK(decoded.tag == 42);
  const auto* parsed = std::get_if<p9p::WalkRequest>(&decoded.request);
  CHECK(parsed != nullptr);
  CHECK(parsed->fid == 7 && parsed->newfid == 8);
  CHECK(parsed->names.size() == 2);
  CHECK(parsed->names[0] == "alpha" && parsed->names[1] == "beta");

  p9p::GetattrResponse getattr;
  getattr.stat.valid = p9p::kStatMode | p9p::kStatSize;
  getattr.stat.qid = p9p::Qid{p9p::kQtfile, 3, 99};
  getattr.stat.mode = 0640u;
  getattr.stat.size = 1234;
  auto response = p9p::encode_rgetattr(getattr, 43, 4096);
  auto reread = p9p::decode_frame(response, 4096);
  CHECK(reread.type == p9p::tRgetattr);
  CHECK(reread.tag == 43);
}

}  // namespace

int main() {
  struct Case {
    const char* name;
    void (*fn)();
  };
  const Case cases[] = {
      {"partial walk failure", test_partial_walk_failure},
      {"in-place walk rollback", test_in_place_walk_rollback},
      {"walk on open fid", test_walk_on_open_fid},
      {"msize and truncation", test_msize_and_truncation},
      {"tag reuse", test_tag_reuse},
      {"version resets fids", test_version_resets_fids},
      {"readdir pagination", test_readdir_pagination},
      {"flush barrier", test_flush_barrier},
      {"unlink keeps open fid", test_unlink_keeps_open_fid_usable},
      {"root escape and permissions", test_root_escape_and_permissions},
      {"extra edge cases", test_extra_edges},
      {"codec roundtrip", test_codec_roundtrip},
  };

  for (const auto& test_case : cases) {
    try {
      test_case.fn();
      std::printf("[ OK ] %s\n", test_case.name);
    } catch (const std::exception& error) {
      std::printf("[FAIL] %s: %s\n", test_case.name, error.what());
      return 1;
    }
  }
  std::printf("All %d cases passed (%d assertions).\n",
              static_cast<int>(sizeof(cases) / sizeof(cases[0])), g_checks);
  return g_failures == 0 ? 0 : 1;
}
