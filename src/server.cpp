#include "p9p/protocol.hpp"

#include <algorithm>
#include <sstream>

namespace p9p {

struct Server::Node {
  std::uint64_t path = 0;
  bool is_dir = false;
  bool unlinked = false;
  std::uint32_t mode = 0;
  std::uint32_t version = 0;
  std::uint64_t mtime = 1;
  std::vector<std::uint8_t> data;
  std::map<std::string, NodePtr> children;
  std::weak_ptr<Node> parent;
};

struct Server::FidEntry {
  NodePtr node;
  bool is_open = false;
  std::uint32_t flags = 0;
  std::uint32_t iounit = 0;
  std::uint64_t readdir_offset = 0;
};

struct Server::SemanticError {
  std::uint32_t errno_code;
};

Server::Server() {
  fids_ = std::make_unique<std::map<std::uint32_t, FidEntry>>();
  in_flight_ = std::make_unique<std::map<std::uint16_t, std::uint64_t>>();
  cancelled_ = std::make_unique<std::map<std::uint64_t, bool>>();
  root_ = std::make_shared<Node>();
  root_->path = 1;
  root_->is_dir = true;
  root_->mode = 0755u;
}

Server::~Server() = default;

std::size_t Server::fid_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return fids_->size();
}

std::uint32_t Server::msize() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return msize_;
}

bool Server::has_flag(std::uint32_t flags, std::uint32_t bit) {
  return (flags & bit) != 0;
}

Qid Server::qid_of(const Node& node) const {
  Qid qid;
  qid.type = node.is_dir ? kQtdir : kQtfile;
  qid.version = node.version;
  qid.path = node.path;
  return qid;
}

Server::FidEntry* Server::find_fid_locked(std::uint32_t fid) {
  auto iter = fids_->find(fid);
  if (iter == fids_->end()) {
    return nullptr;
  }
  return &iter->second;
}

std::optional<std::vector<std::uint8_t>> Server::try_process(
    const std::vector<std::uint8_t>& frame) {
  try {
    return process(frame);
  } catch (const ProtocolError&) {
    return std::nullopt;
  }
}

bool Server::begin_request(std::uint16_t tag) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (tag != kNoTag && in_flight_->count(tag) != 0) {
    return false;
  }
  std::uint64_t token = next_token_++;
  (*in_flight_)[tag] = token;
  (*cancelled_)[token] = false;
  return true;
}

void Server::end_request(std::uint16_t tag) {
  std::lock_guard<std::mutex> lock(mutex_);
  end_request_locked(tag);
}

void Server::end_request_locked(std::uint16_t tag) {
  auto iter = in_flight_->find(tag);
  if (iter == in_flight_->end()) {
    return;
  }
  std::uint64_t token = iter->second;
  in_flight_->erase(iter);
  cancelled_->erase(token);
  cond_.notify_all();
}

bool Server::is_cancelled(std::uint64_t token) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto iter = cancelled_->find(token);
  return iter != cancelled_->end() && iter->second;
}

std::optional<std::uint64_t> Server::request_token(
    std::uint16_t tag) const {
  std::lock_guard<std::mutex> lock(mutex_);
  auto iter = in_flight_->find(tag);
  if (iter == in_flight_->end()) {
    return std::nullopt;
  }
  return iter->second;
}

std::vector<std::uint8_t> Server::process(
    const std::vector<std::uint8_t>& frame) {
  Frame decoded = decode_frame(frame, msize_);
  // Phase 1: short critical section for tag registration. The lock is
  // released afterwards so a concurrent Tflush can mark cancellation and
  // block on the condition variable without deadlocking the victim.
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoded.type != tTversion) {
      if (decoded.tag == kNoTag) {
        return encode_rlerror(kEinval, kNoTag, msize_);
      }
      if (in_flight_->count(decoded.tag) != 0) {
        // Tag reuse while an earlier request with the same tag is still
        // outstanding: the multiplexing contract is violated.
        return encode_rlerror(kEinval, decoded.tag, msize_);
      }
      std::uint64_t token = next_token_++;
      (*in_flight_)[decoded.tag] = token;
      (*cancelled_)[token] = false;
    }
  }

  // Phase 2: per-request critical section. Each handler is serialized, but
  // Tflush drops the lock while waiting on the cancellation barrier.
  std::unique_lock<std::mutex> lock(mutex_);
  active_lock_ = &lock;
  struct ActiveLockGuard {
    Server* server;
    ~ActiveLockGuard() { server->active_lock_ = nullptr; }
  } guard{this};

  try {
    return handle_locked(decoded);
  } catch (const SemanticError& error) {
    return encode_rlerror(error.errno_code, decoded.tag, msize_);
  } catch (...) {
    if (decoded.type != tTversion) {
      auto iter = in_flight_->find(decoded.tag);
      if (iter != in_flight_->end()) {
        cancelled_->erase(iter->second);
        in_flight_->erase(iter);
      }
      cond_.notify_all();
    }
    throw;
  }
}

std::vector<std::uint8_t> Server::handle_locked(const Frame& frame) {
  struct Cleaner {
    Server* server;
    std::uint16_t tag;
    std::uint8_t type;
    ~Cleaner() {
      if (type != tTversion) {
        server->end_request_locked(tag);
      }
    }
  };
  Cleaner cleaner{this, frame.tag, frame.type};

  if (const auto* request = std::get_if<UnknownRequest>(&frame.request)) {
    static_cast<void>(request);
    throw SemanticError{kEio};
  }
  if (const auto* request = std::get_if<VersionRequest>(&frame.request)) {
    return handle_version(frame, *request);
  }
  if (const auto* request = std::get_if<AttachRequest>(&frame.request)) {
    return handle_attach(frame, *request);
  }
  if (const auto* request = std::get_if<WalkRequest>(&frame.request)) {
    return handle_walk(frame, *request);
  }
  if (const auto* request = std::get_if<LopenRequest>(&frame.request)) {
    return handle_lopen(frame, *request);
  }
  if (const auto* request = std::get_if<ReadRequest>(&frame.request)) {
    return handle_read(frame, *request);
  }
  if (const auto* request = std::get_if<WriteRequest>(&frame.request)) {
    return handle_write(frame, *request);
  }
  if (const auto* request = std::get_if<GetattrRequest>(&frame.request)) {
    return handle_getattr(frame, *request);
  }
  if (const auto* request = std::get_if<ReaddirRequest>(&frame.request)) {
    return handle_readdir(frame, *request);
  }
  if (const auto* request = std::get_if<ClunkRequest>(&frame.request)) {
    return handle_clunk(frame, *request);
  }
  if (const auto* request = std::get_if<FlushRequest>(&frame.request)) {
    return handle_flush(frame, *request);
  }
  if (const auto* request = std::get_if<UnlinkatRequest>(&frame.request)) {
    return handle_unlinkat(frame, *request);
  }
  throw SemanticError{kEio};
}

void Server::reset_session_locked() {
  fids_->clear();
  in_flight_->clear();
  cancelled_->clear();
  attached_ = false;
}

std::vector<std::uint8_t> Server::handle_version(
    const Frame& frame, const VersionRequest& request) {
  if (frame.tag != kNoTag) {
    throw SemanticError{kEinval};
  }
  if (request.msize < 64) {
    throw SemanticError{kEinval};
  }
  // A successful version negotiation abandons every prior session: all
  // outstanding requests and active Fids are discarded.
  reset_session_locked();
  std::uint32_t negotiated = std::min(request.msize, kMaxMsize);
  msize_ = negotiated;

  VersionResponse response;
  response.msize = negotiated;
  response.version =
      request.version == "9P2000.L" ? std::string("9P2000.L")
                                    : std::string("unknown");
  return encode_rversion(response, kNoTag, msize_);
}

std::vector<std::uint8_t> Server::handle_attach(
    const Frame& frame, const AttachRequest& request) {
  if (!attached_) {
    attached_ = true;
  }
  if (fids_->count(request.fid) != 0) {
    throw SemanticError{kEexist};
  }
  FidEntry entry;
  entry.node = root_;
  fids_->emplace(request.fid, std::move(entry));

  AttachResponse response;
  response.qid = qid_of(*root_);
  return encode_rattach(response, frame.tag, msize_);
}

Server::NodePtr Server::resolve_child_locked(
    const NodePtr& dir, const std::string& name) const {
  if (!dir->is_dir) {
    throw SemanticError{kEnotdir};
  }
  if (name == ".") {
    return dir;
  }
  if (name == "..") {
    // The root anchors the namespace: ".." at the root stays at the root,
    // so a guest can never escape above the exported tree.
    NodePtr parent = dir->parent.lock();
    return parent ? parent : root_;
  }
  if (name.empty() || name.find('/') != std::string::npos) {
    throw SemanticError{kEnoent};
  }
  auto iter = dir->children.find(name);
  if (iter == dir->children.end()) {
    throw SemanticError{kEnoent};
  }
  return iter->second;
}

std::vector<std::uint8_t> Server::handle_walk(
    const Frame& frame, const WalkRequest& request) {
  if (request.names.size() > kMaxWalk) {
    throw SemanticError{kEnameTooLong};
  }
  FidEntry* source = find_fid_locked(request.fid);
  if (source == nullptr) {
    throw SemanticError{kEnoent};
  }
  if (source->is_open) {
    // Walking from an open Fid is explicitly forbidden by 9P2000.L.
    throw SemanticError{kEinval};
  }
  if (request.newfid != request.fid &&
      fids_->count(request.newfid) != 0) {
    throw SemanticError{kEexist};
  }

  // Build the candidate chain in a temporary entry so a partial failure
  // never mutates either the source or newfid.
  FidEntry candidate;
  candidate.node = source->node;
  std::vector<Qid> walked;
  walked.reserve(request.names.size());

  try {
    for (const std::string& name : request.names) {
      candidate.node = resolve_child_locked(candidate.node, name);
      walked.push_back(qid_of(*candidate.node));
    }
  } catch (const SemanticError&) {
    if (request.newfid == request.fid) {
      // In-place replacement: the original Fid stays untouched.
      throw;
    }
    if (walked.empty()) {
      // Nothing was walked at all: surface the error normally instead of
      // an empty partial-success response.
      throw;
    }
    // Partial success returns the Qids actually walked; newfid is not
    // created.
    WalkResponse response;
    response.qids = std::move(walked);
    return encode_rwalk(response, frame.tag, msize_);
  }

  if (request.newfid == request.fid) {
    // Full success: atomically replace the in-place Fid target while
    // preserving its open-state bookkeeping slot (it cannot be open here).
    source->node = candidate.node;
  } else {
    fids_->emplace(request.newfid, std::move(candidate));
  }

  WalkResponse response;
  response.qids = std::move(walked);
  return encode_rwalk(response, frame.tag, msize_);
}

std::vector<std::uint8_t> Server::handle_lopen(
    const Frame& frame, const LopenRequest& request) {
  FidEntry* entry = find_fid_locked(request.fid);
  if (entry == nullptr) {
    throw SemanticError{kEnoent};
  }
  if (entry->is_open) {
    throw SemanticError{kEinval};
  }
  const Node& node = *entry->node;
  bool wants_write = has_flag(request.flags, kOwrite) ||
                     has_flag(request.flags, kOrdwr);
  if (node.is_dir && wants_write) {
    throw SemanticError{kEisdir};
  }
  if (node.is_dir && !has_flag(request.flags, kOdirectory)) {
    throw SemanticError{kEisdir};
  }
  if (!node.is_dir && has_flag(request.flags, kOdirectory)) {
    throw SemanticError{kEnotdir};
  }
  if (wants_write && (node.mode & 0200u) == 0) {
    throw SemanticError{kEperm};
  }
  if (!wants_write && (node.mode & 0400u) == 0 && !node.is_dir) {
    throw SemanticError{kEperm};
  }

  entry->is_open = true;
  entry->flags = request.flags;
  std::uint32_t iounit = 0;
  if (msize_ > 11) {
    iounit = msize_ - 11;
  }
  entry->iounit = iounit;

  LopenResponse response;
  response.qid = qid_of(node);
  response.iounit = iounit;
  return encode_rlopen(response, frame.tag, msize_);
}

std::vector<std::uint8_t> Server::handle_read(
    const Frame& frame, const ReadRequest& request) {
  FidEntry* entry = find_fid_locked(request.fid);
  if (entry == nullptr || !entry->is_open) {
    throw SemanticError{kEbadf};
  }
  const Node& node = *entry->node;
  bool writable_only = has_flag(entry->flags, kOwrite);
  if (writable_only) {
    throw SemanticError{kEbadf};
  }
  if (node.is_dir) {
    // Plain Tread on a directory is not valid in 9P2000.L; Treaddir is.
    throw SemanticError{kEisdir};
  }

  std::uint64_t offset = request.offset;
  std::uint32_t requested = request.count;
  if (msize_ > 11) {
    requested = std::min(requested, msize_ - 11);
  }
  ReadResponse response;
  if (offset < node.data.size()) {
    std::size_t available = node.data.size() - static_cast<std::size_t>(offset);
    std::size_t take = std::min<std::size_t>(requested, available);
    response.data.assign(node.data.begin() + static_cast<std::ptrdiff_t>(offset),
                         node.data.begin() +
                             static_cast<std::ptrdiff_t>(offset + take));
  }
  return encode_rread(response, frame.tag, msize_);
}

std::vector<std::uint8_t> Server::handle_write(
    const Frame& frame, const WriteRequest& request) {
  FidEntry* entry = find_fid_locked(request.fid);
  if (entry == nullptr || !entry->is_open) {
    throw SemanticError{kEbadf};
  }
  Node& node = *entry->node;
  if (node.is_dir) {
    throw SemanticError{kEisdir};
  }
  bool writable = has_flag(entry->flags, kOwrite) ||
                  has_flag(entry->flags, kOrdwr);
  if (!writable) {
    throw SemanticError{kEbadf};
  }

  std::uint64_t effective_offset = request.offset;
  if (has_flag(entry->flags, kOappend)) {
    effective_offset = node.data.size();
  }
  std::size_t end = static_cast<std::size_t>(effective_offset) +
                    request.data.size();
  if (end > node.data.size()) {
    node.data.resize(end, 0);
  }
  std::copy(request.data.begin(), request.data.end(),
            node.data.begin() +
                static_cast<std::ptrdiff_t>(effective_offset));
  ++node.version;
  node.mtime += 1;

  WriteResponse response;
  response.count = static_cast<std::uint32_t>(request.data.size());
  return encode_rwrite(response, frame.tag, msize_);
}

std::vector<std::uint8_t> Server::handle_getattr(
    const Frame& frame, const GetattrRequest& request) {
  FidEntry* entry = find_fid_locked(request.fid);
  if (entry == nullptr) {
    throw SemanticError{kEnoent};
  }
  const Node& node = *entry->node;

  Stat stat;
  stat.valid = request.req_mask;
  stat.qid = qid_of(node);
  stat.mode = node.mode | (node.is_dir ? static_cast<std::uint32_t>(kModeDir)
                                       : 0u);
  stat.uid = 0;
  stat.gid = 0;
  stat.nlink = node.is_dir ? 2u : 1u;
  stat.rdev = 0;
  stat.size = static_cast<std::uint64_t>(node.data.size());
  stat.blk_size = 512;
  stat.blocks = (stat.size + 511u) / 512u;
  stat.atime_sec = node.mtime;
  stat.atime_nsec = 0;
  stat.mtime_sec = node.mtime;
  stat.mtime_nsec = 0;
  stat.ctime_sec = node.mtime;
  stat.ctime_nsec = 0;

  GetattrResponse response;
  response.stat = stat;
  return encode_rgetattr(response, frame.tag, msize_);
}

namespace {

std::vector<std::string> split_path(const std::string& path) {
  std::vector<std::string> parts;
  std::string current;
  for (char ch : path) {
    if (ch == '/') {
      if (!current.empty()) {
        parts.push_back(current);
        current.clear();
      }
    } else {
      current.push_back(ch);
    }
  }
  if (!current.empty()) {
    parts.push_back(current);
  }
  return parts;
}

std::size_t dir_entry_wire_size(const DirEntry& entry) {
  return 13u + 8u + 1u + 2u + entry.name.size();
}

}  // namespace

std::vector<std::uint8_t> Server::handle_readdir(
    const Frame& frame, const ReaddirRequest& request) {
  FidEntry* entry = find_fid_locked(request.fid);
  if (entry == nullptr || !entry->is_open) {
    throw SemanticError{kEbadf};
  }
  const Node& dir = *entry->node;
  if (!dir.is_dir) {
    throw SemanticError{kEnotdir};
  }
  std::size_t total = dir.children.size();
  // 9P readdir cursors are per-Fid session state. The client resumes with
  // the offset returned in the previous page (or zero to (re)start).
  if (request.offset == 0) {
    entry->readdir_offset = 0;
  } else if (request.offset != entry->readdir_offset) {
    throw SemanticError{kEinval};
  }
  std::size_t start = static_cast<std::size_t>(entry->readdir_offset);
  if (start > total) {
    throw SemanticError{kEinval};
  }

  // Rreaddir carries no length prefix: payload must fit below msize, and
  // the client's count further bounds the response.
  std::uint32_t wire_budget = msize_ - 7u;
  std::uint32_t budget = std::min(request.count, wire_budget);

  ReaddirResponse response;
  std::size_t used = 0;
  std::size_t index = start;
  auto pair = dir.children.begin();
  std::advance(pair, static_cast<std::ptrdiff_t>(start));
  for (; pair != dir.children.end(); ++pair) {
    if (index >= total) {
      break;
    }
    const Node& child = *pair->second;
    DirEntry dir_entry;
    dir_entry.qid = qid_of(child);
    dir_entry.offset = static_cast<std::uint64_t>(index + 1);
    dir_entry.entry_type = dir_entry.qid.type;
    dir_entry.name = pair->first;

    std::size_t entry_size = dir_entry_wire_size(dir_entry);
    if (used + entry_size > budget) {
      // Entries are atomic: stop the page here instead of truncating.
      break;
    }
    used += entry_size;
    entry->readdir_offset = dir_entry.offset;
    response.entries.push_back(std::move(dir_entry));
    ++index;
  }
  return encode_rreaddir(response, frame.tag, msize_);
}

std::vector<std::uint8_t> Server::handle_clunk(
    const Frame& frame, const ClunkRequest& request) {
  if (fids_->erase(request.fid) == 0) {
    throw SemanticError{kEbadf};
  }
  return encode_rclunk(frame.tag, msize_);
}

std::vector<std::uint8_t> Server::handle_flush(
    const Frame& frame, const FlushRequest& request) {
  if (request.oldtag == frame.tag) {
    throw SemanticError{kEinval};
  }
  auto iter = in_flight_->find(request.oldtag);
  if (iter != in_flight_->end()) {
    std::uint64_t token = iter->second;
    (*cancelled_)[token] = true;
    // Cancellation barrier: do not acknowledge until the victim request
    // has actually left the in-flight table.
    if (active_lock_ == nullptr) {
      throw SemanticError{kEio};
    }
    cond_.wait(*active_lock_, [&]() {
      return in_flight_->count(request.oldtag) == 0;
    });
  }
  return encode_rflush(frame.tag, msize_);
}

std::vector<std::uint8_t> Server::handle_unlinkat(
    const Frame& frame, const UnlinkatRequest& request) {
  FidEntry* dir_entry = find_fid_locked(request.dirfid);
  if (dir_entry == nullptr) {
    throw SemanticError{kEnoent};
  }
  NodePtr dir = dir_entry->node;
  if (!dir->is_dir) {
    throw SemanticError{kEnotdir};
  }
  if (request.name.empty() || request.name == "." ||
      request.name == ".." ||
      request.name.find('/') != std::string::npos) {
    throw SemanticError{kEnoent};
  }
  auto child_iter = dir->children.find(request.name);
  if (child_iter == dir->children.end()) {
    throw SemanticError{kEnoent};
  }
  NodePtr target = child_iter->second;
  constexpr std::uint32_t kAtRemovedir = 0x200;
  if (target->is_dir && (request.flags & kAtRemovedir) == 0) {
    throw SemanticError{kEisdir};
  }
  if (!target->is_dir && (request.flags & kAtRemovedir) != 0) {
    throw SemanticError{kEnotdir};
  }
  if (target->is_dir && !target->children.empty()) {
    throw SemanticError{kEperm};
  }

  target->unlinked = true;
  ++target->version;
  dir->children.erase(child_iter);
  ++dir->version;
  return encode_runlinkat(frame.tag, msize_);
}

Server::NodePtr Server::resolve_path_locked(
    const std::string& path) const {
  NodePtr current = root_;
  for (const std::string& part : split_path(path)) {
    if (!current->is_dir) {
      throw ProtocolError("seeding path component is not a directory");
    }
    auto iter = current->children.find(part);
    if (iter == current->children.end()) {
      throw ProtocolError("seeding path does not exist");
    }
    current = iter->second;
  }
  return current;
}

void Server::mkdir(const std::string& path, std::uint32_t mode) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::string> parts = split_path(path);
  if (parts.empty()) {
    throw ProtocolError("mkdir path is empty");
  }
  NodePtr current = root_;
  for (const std::string& part : parts) {
    auto iter = current->children.find(part);
    if (iter == current->children.end()) {
      NodePtr node = std::make_shared<Node>();
      node->path = next_path_++;
      node->is_dir = true;
      node->mode = mode | static_cast<std::uint32_t>(kModeDir);
      node->parent = current;
      current->children.emplace(part, node);
      current = node;
    } else {
      current = iter->second;
      if (!current->is_dir) {
        throw ProtocolError("mkdir component exists as a file");
      }
    }
  }
}

void Server::write_file(const std::string& path,
                        const std::string& contents, std::uint32_t mode) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::string> parts = split_path(path);
  if (parts.empty()) {
    throw ProtocolError("write_file path is empty");
  }
  NodePtr current = root_;
  for (std::size_t index = 0; index + 1 < parts.size(); ++index) {
    auto iter = current->children.find(parts[index]);
    if (iter == current->children.end()) {
      throw ProtocolError("write_file parent directory does not exist");
    }
    current = iter->second;
  }
  const std::string& name = parts.back();
  auto iter = current->children.find(name);
  NodePtr node;
  if (iter == current->children.end()) {
    node = std::make_shared<Node>();
    node->path = next_path_++;
    node->is_dir = false;
    node->mode = mode;
    node->parent = current;
    current->children.emplace(name, node);
  } else {
    node = iter->second;
    if (node->is_dir) {
      throw ProtocolError("write_file target is a directory");
    }
  }
  node->data.assign(contents.begin(), contents.end());
  ++node->version;
  node->mtime += 1;
}

}  // namespace p9p
