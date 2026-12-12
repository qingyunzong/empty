#include "ps_column_store/column_store.hpp"
#include "ps_frame.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <limits>
#include <fcntl.h>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <sys/file.h>
#include <unistd.h>

namespace ps_column_store {

using namespace ps_column_store::internal;

namespace {

struct Source {
  uint64_t id = 0;
  uint64_t sequence = 0;
  uint64_t row_offset = 0;
  uint64_t rows = 0;
  bool is_archive = false;
  std::shared_ptr<IndexedTable> table;
  uint64_t frame_offset = 0;
  uint64_t frame_length = 0;
  fs::path wal_path;
};

void append_values(ColumnValues& output, const TypedColumn& column,
                   const std::vector<uint32_t>& ordinals) {
  switch (column.type) {
    case ColumnType::Int64:
      output.int64_values.reserve(output.int64_values.size() + ordinals.size());
      for (uint32_t ordinal : ordinals)
        output.int64_values.push_back(column.int64_values[ordinal]);
      break;
    case ColumnType::UInt64:
      output.uint64_values.reserve(output.uint64_values.size() + ordinals.size());
      for (uint32_t ordinal : ordinals)
        output.uint64_values.push_back(column.uint64_values[ordinal]);
      break;
    case ColumnType::Float64:
      output.float64_values.reserve(output.float64_values.size() + ordinals.size());
      for (uint32_t ordinal : ordinals)
        output.float64_values.push_back(column.float64_values[ordinal]);
      break;
    case ColumnType::String:
      output.string_values.reserve(output.string_values.size() + ordinals.size());
      for (uint32_t ordinal : ordinals)
        output.string_values.push_back(column.string_values[ordinal]);
      break;
  }
}

uint64_t raw_byte_count(const IndexedTable& table) {
  uint64_t total = 0;
  for (const TypedColumn& column : table.columns) {
    if (column.type == ColumnType::String) {
      for (const auto& value : column.string_values) total += 4 + value.size();
    } else {
      total += table.rows * 8;
    }
  }
  return total;
}

void copy_frame(int output_fd, const fs::path& path, uint64_t offset,
                uint64_t length) {
  int input_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (input_fd < 0)
    throw_error(std::string("open frame failed: ") + std::strerror(errno));
  std::vector<uint8_t> buffer(1 << 20);
  uint64_t remaining = length;
  uint64_t position = offset;
  while (remaining > 0) {
    std::size_t wanted = static_cast<std::size_t>(
        std::min<uint64_t>(remaining, buffer.size()));
    ssize_t count = ::pread(input_fd, buffer.data(), wanted,
                            static_cast<off_t>(position));
    if (count <= 0) {
      ::close(input_fd);
      throw_error("short frame copy");
    }
    write_all_fd(output_fd, buffer.data(), static_cast<std::size_t>(count));
    position += static_cast<uint64_t>(count);
    remaining -= static_cast<uint64_t>(count);
  }
  ::close(input_fd);
}

uint64_t numeric_filename_id(const std::string& name, const char* prefix,
                            const char* suffix) {
  const std::size_t prefix_length = std::strlen(prefix);
  const std::size_t suffix_length = std::strlen(suffix);
  if (name.compare(0, prefix_length, prefix) != 0 ||
      name.size() < prefix_length + suffix_length ||
      name.compare(name.size() - suffix_length, suffix_length, suffix) != 0) {
    return 0;
  }
  return std::stoull(name.substr(prefix_length,
                                 name.size() - prefix_length - suffix_length));
}

}  // namespace

struct Store::Impl {
  fs::path directory;
  StoreOptions options;

  int lock_fd = -1;
  int wal_fd = -1;
  int catalog_fd = -1;
  fs::path wal_path;
  uint64_t wal_generation = 1;

  std::atomic<uint64_t> next_batch_id{1};
  uint64_t next_sequence = 0;
  uint64_t next_checkpoint = 1;
  uint64_t next_archive_id = 1;
  std::atomic<uint64_t> total_rows{0};
  std::atomic<uint64_t> wal_bytes{0};
  std::atomic<uint64_t> logical_bytes{0};

  std::mutex append_mu;
  std::mutex archive_mu;
  mutable std::mutex schema_mu;
  mutable std::shared_mutex catalog_mu;
  std::vector<std::shared_ptr<Source>> sources;
  std::vector<ColumnSpec> schema;

  std::thread worker;
  std::mutex worker_mu;
  std::condition_variable worker_cv;
  bool worker_stop = false;
  std::atomic<bool> worker_running{false};
  std::atomic<bool> archiving{false};

  Impl(std::string path, StoreOptions opts)
      : directory(std::move(path)), options(std::move(opts)) {
    open();
    if (options.start_background_archive)
      start_worker(options.background_archive_interval);
  }

  ~Impl() { shutdown(); }

  void emit_error(const std::string& message) const {
    if (!options.error_sink) return;
    try {
      options.error_sink(message);
    } catch (...) {
    }
  }

  std::vector<ColumnSpec> schema_snapshot() const {
    std::lock_guard<std::mutex> lock(schema_mu);
    return schema;
  }

  void shutdown() {
    stop_worker();
    if (wal_fd >= 0) ::close(wal_fd);
    if (catalog_fd >= 0) ::close(catalog_fd);
    if (lock_fd >= 0) {
      ::flock(lock_fd, LOCK_UN);
      ::close(lock_fd);
    }
    wal_fd = catalog_fd = lock_fd = -1;
  }

  void open() {
    std::error_code ec;
    if (fs::exists(directory, ec)) {
      if (!fs::is_directory(directory, ec))
        throw Error("store path is not a directory: " + directory.string());
    } else if (options.create_if_missing) {
      fs::create_directories(directory, ec);
      if (ec) throw Error("create store directory: " + ec.message());
    } else {
      throw Error("store directory does not exist: " + directory.string());
    }
    fs::create_directories(directory / "tmp", ec);

    lock_fd = ::open((directory / "store.lock").c_str(),
                     O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_fd < 0)
      throw_error(std::string("open lock failed: ") + std::strerror(errno));
    if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
      const int saved = errno;
      ::close(lock_fd);
      lock_fd = -1;
      throw Error(std::string("store is locked by another process: ") +
                  std::strerror(saved));
    }

    const fs::path catalog_path = directory / "catalog.log";
    std::unordered_set<uint64_t> archived_ids;
    std::unordered_map<uint64_t, CheckpointArchive> archives;
    wal_path = directory / "wal-000001.wal";

    for (const FrameRecord& record : recover_frames(catalog_path, true)) {
      if (record.kind != kFrameCheckpoint) continue;
      CheckpointRecord cp = parse_checkpoint(record.payload);
      next_checkpoint = std::max(next_checkpoint, cp.checkpoint_sequence + 1);
      next_sequence = std::max(next_sequence, cp.next_batch_sequence);
      wal_generation = cp.wal_generation;
      if (!cp.wal_filename.empty()) wal_path = directory / cp.wal_filename;
      for (const auto& archive : cp.archives) {
        archives[archive.archive_id] = archive;
        next_archive_id = std::max(next_archive_id, archive.archive_id + 1);
      }
      for (uint64_t id : cp.archived_batch_ids) {
        archived_ids.insert(id);
        raise_batch_id_watermark(id + 1);
      }
    }

    for (const FrameRecord& record : recover_frames(wal_path, true)) {
      if (record.kind != kFrameBatch) continue;
      IndexedTable table = parse_table_payload(record.payload);
      table.sequence = record.sequence;
      table.row_offset = record.row_offset;
      table.rows = record.row_count;
      if (archived_ids.count(table.source_id)) continue;

      auto source = std::make_shared<Source>();
      source->id = table.source_id;
      source->sequence = record.sequence;
      source->row_offset = record.row_offset;
      source->rows = record.row_count;
      source->table = std::make_shared<IndexedTable>(std::move(table));
      source->frame_offset = record.offset;
      source->frame_length = record.end - record.offset;
      source->wal_path = wal_path;
      sources.push_back(source);

      next_sequence = std::max(next_sequence, record.sequence + 1);
      raise_batch_id_watermark(source->id + 1);
      total_rows.store(std::max(total_rows.load(),
                                record.row_offset + record.row_count),
                       std::memory_order_relaxed);
    }

    for (const auto& [archive_id, descriptor] : archives) {
      std::vector<FrameRecord> records =
          recover_frames(directory / descriptor.filename, false);
      if (records.empty() || records.back().kind != kFrameArchive)
        throw Error("missing or corrupt archive segment: " +
                    descriptor.filename);
      IndexedTable table = parse_table_payload(records.back().payload);
      table.source_id = archive_id;
      table.row_offset = descriptor.row_offset;
      table.rows = descriptor.rows;

      auto source = std::make_shared<Source>();
      source->id = archive_id;
      source->row_offset = descriptor.row_offset;
      source->rows = descriptor.rows;
      source->is_archive = true;
      source->table = std::make_shared<IndexedTable>(std::move(table));
      sources.push_back(source);
      total_rows.store(std::max(total_rows.load(),
                                descriptor.row_offset + descriptor.rows),
                       std::memory_order_relaxed);
    }

    std::sort(sources.begin(), sources.end(),
              [](const auto& left, const auto& right) {
                return left->row_offset < right->row_offset;
              });
    if (!sources.empty()) schema = sources.front()->table->schema;
    cleanup_orphans(archives);

    wal_fd = open_append_log(wal_path);
    catalog_fd = open_append_log(catalog_path);
    wal_bytes.store(fs::file_size(wal_path, ec), std::memory_order_relaxed);
    if (ec) wal_bytes.store(0, std::memory_order_relaxed);
  }

  void raise_batch_id_watermark(uint64_t desired) {
    uint64_t expected = next_batch_id.load(std::memory_order_relaxed);
    while (desired > expected &&
           !next_batch_id.compare_exchange_weak(
               expected, desired, std::memory_order_relaxed)) {
    }
  }

  void cleanup_orphans(
      const std::unordered_map<uint64_t, CheckpointArchive>& archives) {
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory, ec)) {
      if (ec) break;
      const std::string name = entry.path().filename().string();
      if (name.rfind("archive-", 0) == 0 &&
          name.size() > 12 && name.compare(name.size() - 4, 4, ".arc") == 0) {
        const uint64_t id = numeric_filename_id(name, "archive-", ".arc");
        if (!archives.count(id)) fs::remove(entry.path(), ec);
      } else if (name.rfind("wal-", 0) == 0 &&
                 name.size() > 8 && name.compare(name.size() - 4, 4, ".wal") == 0 &&
                 entry.path() != wal_path) {
        fs::remove(entry.path(), ec);
      }
    }
    const fs::path tmp = directory / "tmp";
    if (fs::exists(tmp, ec)) {
      for (const fs::directory_entry& entry : fs::directory_iterator(tmp, ec))
        fs::remove_all(entry.path(), ec);
    }
    fsync_directory(directory);
  }

  const ColumnValues* find_column(const Batch& batch,
                                  const ColumnSpec& spec) const {
    for (const ColumnValues& column : batch.columns)
      if (column.name == spec.name) return &column;
    return nullptr;
  }

  IndexedTable prepare(const Batch& batch) {
    if (batch.columns.empty()) throw Error("empty batch");
    std::vector<ColumnSpec> inferred;
    std::unordered_set<std::string> names;
    uint64_t rows = 0;

    for (const ColumnValues& column : batch.columns) {
      if (column.name.empty() || !names.insert(column.name).second)
        throw Error("invalid or duplicate column name");
      uint64_t size = 0;
      switch (column.type) {
        case ColumnType::Int64: size = column.int64_values.size(); break;
        case ColumnType::UInt64: size = column.uint64_values.size(); break;
        case ColumnType::Float64: size = column.float64_values.size(); break;
        case ColumnType::String: size = column.string_values.size(); break;
      }
      if (size == 0) throw Error("zero-row column: " + column.name);
      if (rows == 0) rows = size;
      if (rows != size) throw Error("batch column row counts differ");
      inferred.emplace_back(column.name, column.type);
    }

    std::vector<ColumnSpec> active_schema;
    {
      std::lock_guard<std::mutex> lock(schema_mu);
      if (schema.empty()) schema = inferred;
      if (schema.size() != batch.columns.size())
        throw Error("batch schema width mismatch");
      active_schema = schema;
    }

    IndexedTable table;
    table.schema = active_schema;
    table.rows = rows;
    table.columns.reserve(active_schema.size());
    for (const ColumnSpec& spec : active_schema) {
      const ColumnValues* input = find_column(batch, spec);
      if (!input || input->type != spec.type)
        throw Error("missing or mistyped column: " + spec.name);
      TypedColumn column;
      column.name = spec.name;
      column.type = spec.type;
      switch (spec.type) {
        case ColumnType::Int64: column.int64_values = input->int64_values; break;
        case ColumnType::UInt64: column.uint64_values = input->uint64_values; break;
        case ColumnType::Float64: column.float64_values = input->float64_values; break;
        case ColumnType::String: column.string_values = input->string_values; break;
      }
      build_range_index(column);
      table.columns.push_back(std::move(column));
    }
    logical_bytes.fetch_add(raw_byte_count(table), std::memory_order_relaxed);
    return table;
  }

  AppendResult append(const Batch& batch) {
    IndexedTable table = prepare(batch);
    const uint64_t rows = table.rows;
    const uint64_t batch_id = next_batch_id.fetch_add(1, std::memory_order_relaxed);
    table.source_id = batch_id;
    std::vector<uint8_t> payload =
        serialize_table_payload(table, options.wal_block_rows);

    std::lock_guard<std::mutex> append_lock(append_mu);
    const uint64_t sequence = next_sequence++;
    const uint64_t offset = total_rows.load(std::memory_order_relaxed);
    total_rows.store(offset + rows, std::memory_order_relaxed);
    const uint64_t frame_length = sizeof(FrameHeader) + payload.size() + 4;
    append_frame(wal_fd, kFrameBatch, sequence, offset, rows,
                 static_cast<uint32_t>(schema.size()), payload);
    if (options.sync_each_append && ::fsync(wal_fd) != 0)
      throw_error(std::string("fsync WAL: ") + std::strerror(errno));

    const uint64_t new_wal_bytes = wal_bytes.load() + frame_length;
    wal_bytes.store(new_wal_bytes);

    auto source = std::make_shared<Source>();
    source->id = batch_id;
    source->sequence = sequence;
    source->row_offset = offset;
    source->rows = rows;
    source->table = std::make_shared<IndexedTable>(std::move(table));
    source->frame_offset = new_wal_bytes - frame_length;
    source->frame_length = frame_length;
    source->wal_path = wal_path;
    {
      std::unique_lock<std::shared_mutex> lock(catalog_mu);
      sources.push_back(source);
    }
    return {batch_id, sequence, offset, rows};
  }

  void validate(const std::vector<Predicate>& predicates,
                 const std::vector<ColumnSpec>& active_schema) const {
    for (const Predicate& predicate : predicates) {
      bool found = false;
      for (const ColumnSpec& spec : active_schema) {
        if (spec.name == predicate.column) {
          if (spec.type != predicate.type)
            throw Error("predicate type mismatch: " + predicate.column);
          found = true;
          break;
        }
      }
      if (!found) throw Error("unknown predicate column: " + predicate.column);
    }
  }

  QueryResult query(const std::vector<Predicate>& predicates,
                    const QueryOptions& query_options) const {
    const std::vector<ColumnSpec> active_schema = schema_snapshot();
    validate(predicates, active_schema);

    std::vector<std::shared_ptr<Source>> snapshot;
    {
      std::shared_lock<std::shared_mutex> lock(catalog_mu);
      snapshot = sources;
    }

    std::vector<ColumnSpec> projected = query_options.projected_columns.empty()
        ? active_schema
        : [&] {
            std::vector<ColumnSpec> result;
            for (const auto& name : query_options.projected_columns) {
              bool found = false;
              for (const auto& spec : active_schema)
                if (spec.name == name) {
                  result.push_back(spec);
                  found = true;
                  break;
                }
              if (!found) throw Error("unknown projected column: " + name);
            }
            return result;
          }();

    QueryResult result;
    if (query_options.return_values) {
      for (const ColumnSpec& spec : projected) {
        ColumnValues values;
        values.name = spec.name;
        values.type = spec.type;
        result.columns.push_back(std::move(values));
      }
    }

    const bool collect =
        query_options.return_values || query_options.return_row_ids;
    struct SourceMatch {
      std::shared_ptr<Source> source;
      std::vector<uint32_t> ordinals;
    };
    std::vector<SourceMatch> collected;
    uint64_t total_matches = 0;
    uint64_t emitted = 0;

    for (const auto& source : snapshot) {
      Bitmap candidate(source->rows);
      if (predicates.empty()) {
        for (uint64_t& word : candidate.words()) word = ~0ULL;
        if (source->rows % 64)
          candidate.words().back() = (1ULL << (source->rows % 64)) - 1;
      } else {
        for (std::size_t i = 0; i < predicates.size(); ++i) {
          const Predicate& predicate = predicates[i];
          const std::size_t column = source->table->column_index(predicate.column);
          Bitmap bits(source->rows);
          apply_predicate(predicate, source->table->columns[column], bits);
          if (i == 0) candidate = std::move(bits);
          else candidate.intersect_with(bits);
        }
      }

      const uint64_t matches = candidate.count();
      total_matches += matches;
      if (!collect) continue;

      uint64_t take = matches;
      if (query_options.limit)
        take = std::min(matches, query_options.limit - emitted);
      else
        take = matches;
      std::vector<uint32_t> ordinals;
      ordinals.reserve(static_cast<std::size_t>(take));
      candidate.for_each_set([&](uint64_t row) {
        if (ordinals.size() < take) ordinals.push_back(static_cast<uint32_t>(row));
      });
      emitted += ordinals.size();
      if (!ordinals.empty())
        collected.push_back({source, std::move(ordinals)});
    }

    result.matched_rows = total_matches;
    if (collect) {
      if (query_options.return_row_ids)
        result.row_ids.reserve(static_cast<std::size_t>(emitted));
      if (query_options.return_values) {
        for (ColumnValues& column : result.columns) {
          switch (column.type) {
            case ColumnType::Int64:
              column.int64_values.reserve(static_cast<std::size_t>(emitted));
              break;
            case ColumnType::UInt64:
              column.uint64_values.reserve(static_cast<std::size_t>(emitted));
              break;
            case ColumnType::Float64:
              column.float64_values.reserve(static_cast<std::size_t>(emitted));
              break;
            case ColumnType::String:
              column.string_values.reserve(static_cast<std::size_t>(emitted));
              break;
          }
        }
      }
      for (const SourceMatch& match : collected) {
        if (query_options.return_row_ids) {
          for (uint32_t ordinal : match.ordinals)
            result.row_ids.push_back(match.source->row_offset + ordinal);
        }
        if (query_options.return_values) {
          for (std::size_t i = 0; i < projected.size(); ++i) {
            const std::size_t column =
                match.source->table->column_index(projected[i].name);
            append_values(result.columns[i], match.source->table->columns[column],
                          match.ordinals);
          }
        }
      }
    }

    result.truncated = query_options.limit != 0 &&
                       total_matches > query_options.limit;
    return result;
  }

  StoreStats stats() const {
    StoreStats result;
    result.total_rows = total_rows.load();
    result.wal_bytes = wal_bytes.load();
    result.logical_uncompressed_bytes = logical_bytes.load();
    result.background_archive_running = worker_running.load();
    result.archive_in_progress = archiving.load();

    std::shared_lock<std::shared_mutex> lock(catalog_mu);
    for (const auto& source : sources) {
      ++result.live_batches;
      if (source->is_archive) ++result.archive_segments;
      else ++result.pending_wal_batches;
    }

    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory, ec)) {
      if (ec || !entry.is_regular_file()) continue;
      const uint64_t size = static_cast<uint64_t>(entry.file_size(ec));
      result.disk_bytes += size;
      const std::string name = entry.path().filename().string();
      if (name.rfind("archive-", 0) == 0 &&
          name.compare(name.size() - 4, 4, ".arc") == 0)
        result.archive_bytes += size;
    }
    return result;
  }

  void repair_logs() {
    std::lock_guard<std::mutex> lock(append_mu);
    recover_frames(wal_path, true);
    recover_frames(directory / "catalog.log", true);
    wal_bytes.store(fs::file_size(wal_path));
  }

  void start_worker(std::chrono::milliseconds interval) {
    if (worker_running.load()) return;
    {
      std::lock_guard<std::mutex> lock(worker_mu);
      worker_stop = false;
    }
    worker = std::thread([this, interval] {
      std::unique_lock<std::mutex> lock(worker_mu);
      while (!worker_stop) {
        if (worker_cv.wait_for(lock, interval, [this] { return worker_stop; }))
          break;
        lock.unlock();
        try {
          maybe_archive();
        } catch (const std::exception& error) {
          emit_error(std::string("background archive failed: ") + error.what());
        }
        lock.lock();
      }
    });
    worker_running.store(true);
  }

  void stop_worker() {
    {
      std::lock_guard<std::mutex> lock(worker_mu);
      worker_stop = true;
    }
    worker_cv.notify_all();
    if (worker.joinable()) worker.join();
    worker_running.store(false);
  }

  void maybe_archive() {
    StoreStats current = stats();
    if (current.wal_bytes >= options.archive_wal_bytes ||
        current.pending_wal_batches >= options.archive_min_batches)
      archive_once();
  }

  void archive() { archive_once(); }

  void archive_once() {
    bool expected = false;
    if (!archiving.compare_exchange_strong(expected, true)) {
      std::lock_guard<std::mutex> lock(archive_mu);
      return;
    }
    struct Guard {
      std::atomic<bool>& flag;
      ~Guard() { flag.store(false); }
    } guard{archiving};
    std::lock_guard<std::mutex> archive_lock(archive_mu);

    std::vector<std::shared_ptr<Source>> hot;
    {
      std::shared_lock<std::shared_mutex> lock(catalog_mu);
      for (const auto& source : sources)
        if (!source->is_archive) hot.push_back(source);
    }
    if (hot.empty()) return;
    std::sort(hot.begin(), hot.end(), [](const auto& left, const auto& right) {
      return left->row_offset < right->row_offset;
    });

    const std::vector<ColumnSpec> active_schema = schema_snapshot();
    const uint64_t archive_id = next_archive_id++;
    const std::string filename = "archive-" + std::to_string(archive_id) + ".arc";
    const fs::path final_path = directory / filename;
    const fs::path temp_path = directory / "tmp" /
        ("archive-" + std::to_string(archive_id) + "-" +
         std::to_string(static_cast<uint64_t>(::getpid())) + ".tmp");

    IndexedTable merged;
    merged.source_id = archive_id;
    merged.schema = active_schema;
    merged.row_offset = hot.front()->row_offset;
    for (const ColumnSpec& spec : active_schema) {
      TypedColumn column;
      column.name = spec.name;
      column.type = spec.type;
      merged.columns.push_back(std::move(column));
    }

    for (const auto& batch : hot) {
      merged.rows += batch->rows;
      merged.source_batch_ids.push_back(batch->id);
      for (std::size_t i = 0; i < active_schema.size(); ++i) {
        const TypedColumn& input =
            batch->table->columns[batch->table->column_index(active_schema[i].name)];
        TypedColumn& output = merged.columns[i];
        switch (active_schema[i].type) {
          case ColumnType::Int64:
            output.int64_values.insert(output.int64_values.end(),
                                        input.int64_values.begin(),
                                        input.int64_values.end());
            break;
          case ColumnType::UInt64:
            output.uint64_values.insert(output.uint64_values.end(),
                                        input.uint64_values.begin(),
                                        input.uint64_values.end());
            break;
          case ColumnType::Float64:
            output.float64_values.insert(output.float64_values.end(),
                                         input.float64_values.begin(),
                                         input.float64_values.end());
            break;
          case ColumnType::String:
            output.string_values.insert(output.string_values.end(),
                                        input.string_values.begin(),
                                        input.string_values.end());
            break;
        }
      }
    }
    for (TypedColumn& column : merged.columns) build_range_index(column);

    std::vector<uint8_t> payload =
        serialize_table_payload(merged, options.archive_block_rows);
    int temp_fd = ::open(temp_path.c_str(),
                         O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (temp_fd < 0) throw_error("create archive temp");
    try {
      append_frame(temp_fd, kFrameArchive, archive_id, merged.row_offset,
                   merged.rows, static_cast<uint32_t>(active_schema.size()),
                   payload);
      if (::fsync(temp_fd) != 0) throw_error("fsync archive");
    } catch (...) {
      ::close(temp_fd);
      fs::remove(temp_path);
      throw;
    }
    ::close(temp_fd);
    fs::rename(temp_path, final_path);
    fsync_directory(directory);

    std::lock_guard<std::mutex> append_lock(append_mu);
    std::unique_lock<std::shared_mutex> catalog_lock(catalog_mu);

    std::unordered_set<uint64_t> archived_ids;
    for (const auto& batch : hot) archived_ids.insert(batch->id);

    std::vector<std::shared_ptr<Source>> current;
    for (const auto& source : sources)
      if (!source->is_archive) current.push_back(source);
    std::sort(current.begin(), current.end(), [](const auto& left, const auto& right) {
      return left->row_offset < right->row_offset;
    });
    std::vector<std::shared_ptr<Source>> retained;
    for (const auto& batch : current)
      if (!archived_ids.count(batch->id)) retained.push_back(batch);

    const uint64_t new_generation = wal_generation + 1;
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%06llu",
                  static_cast<unsigned long long>(new_generation));
    const std::string new_wal_name = std::string("wal-") + buffer + ".wal";
    const fs::path new_wal_path = directory / new_wal_name;
    int new_wal_fd = ::open(new_wal_path.c_str(),
                            O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (new_wal_fd < 0) throw_error("create new WAL");
    uint64_t copied = 0;
    try {
      for (const auto& batch : retained) {
        copy_frame(new_wal_fd, batch->wal_path, batch->frame_offset,
                   batch->frame_length);
        batch->frame_offset = copied;
        batch->wal_path = new_wal_path;
        copied += batch->frame_length;
      }
      if (::fsync(new_wal_fd) != 0) throw_error("fsync new WAL");
    } catch (...) {
      ::close(new_wal_fd);
      throw;
    }
    ::close(new_wal_fd);

    CheckpointRecord checkpoint;
    checkpoint.checkpoint_sequence = next_checkpoint++;
    checkpoint.next_batch_sequence = next_sequence;
    checkpoint.wal_generation = new_generation;
    checkpoint.wal_filename = new_wal_name;
    CheckpointArchive descriptor;
    descriptor.archive_id = archive_id;
    descriptor.filename = filename;
    descriptor.row_offset = merged.row_offset;
    descriptor.rows = merged.rows;
    descriptor.source_batch_ids = merged.source_batch_ids;
    checkpoint.archives.push_back(descriptor);
    checkpoint.archived_batch_ids = merged.source_batch_ids;

    std::vector<uint8_t> checkpoint_payload = serialize_checkpoint(checkpoint);
    append_frame(catalog_fd, kFrameCheckpoint, checkpoint.checkpoint_sequence,
                 0, 0, 0, checkpoint_payload);
    if (::fsync(catalog_fd) != 0) throw_error("fsync catalog");

    std::vector<std::shared_ptr<Source>> new_sources;
    new_sources.reserve(sources.size() + 1);
    for (const auto& source : sources) {
      if (!source->is_archive && archived_ids.count(source->id)) continue;
      new_sources.push_back(source);
    }
    auto archive_source = std::make_shared<Source>();
    archive_source->id = archive_id;
    archive_source->row_offset = merged.row_offset;
    archive_source->rows = merged.rows;
    archive_source->is_archive = true;
    archive_source->table = std::make_shared<IndexedTable>(std::move(merged));
    new_sources.push_back(archive_source);
    std::sort(new_sources.begin(), new_sources.end(),
              [](const auto& left, const auto& right) {
                return left->row_offset < right->row_offset;
              });
    sources.swap(new_sources);

    const fs::path old_wal_path = wal_path;
    if (wal_fd >= 0) ::close(wal_fd);
    wal_fd = open_append_log(new_wal_path);
    wal_path = new_wal_path;
    wal_generation = new_generation;
    wal_bytes.store(copied);

    std::error_code ec;
    fs::remove(old_wal_path, ec);
    fsync_directory(directory);
  }
};

Store::Store(std::string directory, StoreOptions options)
    : impl_(std::make_unique<Impl>(std::move(directory), std::move(options))) {}
Store::~Store() = default;

AppendResult Store::append(const Batch& batch) { return impl_->append(batch); }

uint64_t Store::count(const std::vector<Predicate>& predicates) const {
  QueryOptions options;
  options.return_values = false;
  options.return_row_ids = false;
  return query(predicates, options).matched_rows;
}

QueryResult Store::query(const std::vector<Predicate>& predicates,
                         QueryOptions options) const {
  return impl_->query(predicates, options);
}

void Store::archive() { impl_->archive(); }
void Store::start_background_archive(std::chrono::milliseconds interval) {
  impl_->start_worker(interval);
}
void Store::stop_background_archive() { impl_->stop_worker(); }
StoreStats Store::stats() const { return impl_->stats(); }
std::vector<ColumnSpec> Store::schema() const { return impl_->schema_snapshot(); }
std::string Store::directory() const { return impl_->directory.string(); }
void Store::repair() { impl_->repair_logs(); }

}  // namespace ps_column_store
