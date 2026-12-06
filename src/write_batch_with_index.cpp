#include "wbwi/write_batch_with_index.h"

#include <cassert>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wbwi {

namespace {

constexpr uint32_t kMagic = 0x49425757;  // "WWBI"
constexpr size_t kHeaderSize = 12;

void EncodeFixed32(char* buf, uint32_t value) {
  buf[0] = static_cast<char>(value & 0xffU);
  buf[1] = static_cast<char>((value >> 8) & 0xffU);
  buf[2] = static_cast<char>((value >> 16) & 0xffU);
  buf[3] = static_cast<char>((value >> 24) & 0xffU);
}

void AppendVarint32(std::string* dst, uint32_t value) {
  while (value >= 0x80U) {
    dst->push_back(static_cast<char>((value & 0x7fU) | 0x80U));
    value >>= 7;
  }
  dst->push_back(static_cast<char>(value));
}

bool DecodeVarint32(std::string_view* input, uint32_t* out) {
  uint32_t result = 0;
  for (size_t i = 0; i < input->size() && i < 5U; ++i) {
    uint32_t byte = static_cast<uint32_t>(static_cast<uint8_t>((*input)[i]));
    if (i == 4U && byte > 0x0fU) {
      return false;
    }
    if (byte < 0x80U) {
      result |= byte << (7U * static_cast<uint32_t>(i));
      input->remove_prefix(i + 1U);
      *out = result;
      return true;
    }
    result |= (byte & 0x7fU) << (7U * static_cast<uint32_t>(i));
  }
  return false;
}

struct Record {
  ValueType type;
  std::string_view key;
  std::string_view value;
};

bool ReadRecord(std::string_view* input, Record* record) {
  if (input->empty()) {
    return false;
  }
  uint8_t tag = static_cast<uint8_t>((*input)[0]);
  if (tag > static_cast<uint8_t>(ValueType::kSingleDeletion)) {
    return false;
  }
  record->type = static_cast<ValueType>(tag);
  input->remove_prefix(1);

  uint32_t key_len = 0;
  if (!DecodeVarint32(input, &key_len) || input->size() < key_len) {
    return false;
  }
  record->key = input->substr(0, key_len);
  input->remove_prefix(key_len);

  uint32_t value_len = 0;
  if (!DecodeVarint32(input, &value_len) || input->size() < value_len) {
    return false;
  }
  record->value = input->substr(0, value_len);
  input->remove_prefix(value_len);
  return true;
}

bool IsTombstone(ValueType type) {
  return type == ValueType::kDeletion ||
         type == ValueType::kSingleDeletion;
}

struct IndexEntry {
  ValueType type;
  size_t offset;
  size_t length;
};

struct KeyEntry {
  std::vector<IndexEntry> entries;
};

struct SavePointInternal {
  size_t rep_size;
  size_t count;
  // First time a key is touched while this save point is active: a full copy
  // of the per-key index captured before that first mutation. An absent key
  // means the key did not exist yet (roll back to "not present").
  std::unordered_map<std::string, std::vector<IndexEntry>> first_snapshot;
};

struct BatchEffect {
  WriteBatchWithIndex::ReadResult kind =
      WriteBatchWithIndex::ReadResult::kNotFound;
  std::string value;
  std::vector<std::string_view> operands;
  bool saw_tombstone = false;
};

using IndexMap = std::map<std::string, KeyEntry, std::less<>>;

}  // namespace

namespace detail {

struct Impl {
  bool overwrite_key = false;
  const MergeOperator* merge_operator = nullptr;
  std::string rep;
  uint32_t count = 0;
  IndexMap index;
  std::vector<SavePointInternal> save_points;

  void InitRep() {
    rep.clear();
    rep.resize(kHeaderSize, '\0');
    EncodeFixed32(rep.data(), kMagic);
    EncodeFixed32(rep.data() + 4, 0U);  // sequence number, unused
    EncodeFixed32(rep.data() + 8, 0U);  // record count
    count = 0;
  }

  void UpdateHeaderCount() { EncodeFixed32(rep.data() + 8, count); }

  bool ReadEntry(const IndexEntry& index_entry, Record* record) const {
    std::string_view input(rep.data() + index_entry.offset,
                           index_entry.length);
    return ReadRecord(&input, record);
  }

  // Fold a contiguous run of merge operands onto an optional base value.
  Status FoldOperands(const std::optional<std::string>& base,
                      const std::vector<std::string_view>& operands,
                      std::string* result) const {
    if (merge_operator == nullptr) {
      return Status::InvalidArgument(
          "merge operator required to fold Merge operands");
    }
    std::string error;
    bool ok = merge_operator->FullMergeV2(
        base.has_value() ? std::string_view(*base) : std::string_view(),
        base.has_value(), operands.data(), operands.size(), result, &error);
    if (!ok) {
      return Status::Corruption("merge operator failed: " + error);
    }
    return Status::OK();
  }

  // Compute the externally visible effect of every record stored for one key.
  //
  // State machine over the per-key history:
  //   - kEmpty  : no live value (start, or right after a tombstone)
  //   - kValue  : a concrete value is buffered
  // Trailing Merge operands fold onto the live value; when no live value
  // exists they are reported as MergeOnly so callers can fold them onto the
  // baseline snapshot instead.
  Status BuildEffect(const KeyEntry& key_entry, BatchEffect* effect) const {
    effect->kind = WriteBatchWithIndex::ReadResult::kNotFound;
    effect->value.clear();
    effect->operands.clear();
    if (key_entry.entries.empty()) {
      return Status::OK();
    }

    enum class KeyState { kEmpty, kValue };
    KeyState state = KeyState::kEmpty;
    std::string current;
    std::vector<std::string_view> operands;

    auto flush_operands = [&](bool value_exists) -> Status {
      if (operands.empty()) {
        return Status::OK();
      }
      std::optional<std::string> base;
      if (value_exists) {
        base = current;
      }
      std::string folded;
      Status status = FoldOperands(base, operands, &folded);
      if (!status.ok()) {
        return status;
      }
      current = std::move(folded);
      state = KeyState::kValue;
      operands.clear();
      return Status::OK();
    };

    for (const IndexEntry& index_entry : key_entry.entries) {
      Record record;
      if (!ReadEntry(index_entry, &record)) {
        return Status::Corruption("corrupt write batch record");
      }
      if (record.type == ValueType::kValue) {
        Status status = flush_operands(state == KeyState::kValue);
        if (!status.ok()) {
          return status;
        }
        current = std::string(record.value);
        state = KeyState::kValue;
      } else if (IsTombstone(record.type)) {
        Status status = flush_operands(state == KeyState::kValue);
        if (!status.ok()) {
          return status;
        }
        current.clear();
        state = KeyState::kEmpty;
        effect->saw_tombstone = true;
      } else {
        operands.push_back(record.value);
      }
    }

    if (!operands.empty()) {
      if (state == KeyState::kValue) {
        Status status = flush_operands(true);
        if (!status.ok()) {
          return status;
        }
        effect->value = current;
        effect->kind = WriteBatchWithIndex::ReadResult::kValue;
      } else {
        effect->operands = operands;
        effect->kind = WriteBatchWithIndex::ReadResult::kMergeOnly;
      }
    } else if (state == KeyState::kValue) {
      effect->value = current;
      effect->kind = WriteBatchWithIndex::ReadResult::kValue;
    } else {
      effect->kind = WriteBatchWithIndex::ReadResult::kTombstone;
    }
    return Status::OK();
  }

  Status Append(ValueType type, std::string_view key,
                std::string_view value) {
    auto existing = index.find(key);
    if (!save_points.empty()) {
      if (existing != index.end()) {
        save_points.back().first_snapshot.emplace(std::string(key),
                                                  existing->second.entries);
      } else {
        save_points.back().first_snapshot.emplace(std::string(key),
                                                  std::vector<IndexEntry>{});
      }
    }

    size_t offset = rep.size();
    rep.push_back(static_cast<char>(static_cast<uint8_t>(type)));
    AppendVarint32(&rep, static_cast<uint32_t>(key.size()));
    rep.append(key.data(), key.size());
    AppendVarint32(&rep, static_cast<uint32_t>(value.size()));
    rep.append(value.data(), value.size());
    size_t record_length = rep.size() - offset;
    ++count;
    UpdateHeaderCount();

    auto map_it = existing != index.end()
                      ? existing
                      : index.emplace(std::string(key), KeyEntry()).first;
    KeyEntry& key_entry = map_it->second;

    if (overwrite_key &&
        (type == ValueType::kValue || IsTombstone(type))) {
      // Only a fresh Put/Delete discards the buffered per-key history; Merge
      // entries keep stacking (a merge after a delete folds onto an empty base).
      key_entry.entries.clear();
    }
    key_entry.entries.push_back(IndexEntry{type, offset, record_length});
    return Status::OK();
  }
};

}  // namespace detail

namespace {

// Iterator over the batch index itself; tombstone keys are visible with an
// empty value. The batch must outlive every iterator created from it.
class BatchIteratorImpl final : public Iterator {
 public:
  explicit BatchIteratorImpl(const detail::Impl* impl) : impl_(impl) {
    map_it_ = impl_->index.end();
  }

  bool Valid() const override { return map_it_ != impl_->index.end(); }

  void Seek(std::string_view target) override {
    map_it_ = impl_->index.lower_bound(target);
    Refresh();
  }
  void SeekForPrev(std::string_view target) override {
    auto it = impl_->index.upper_bound(target);
    map_it_ =
        (it == impl_->index.begin()) ? impl_->index.end() : std::prev(it);
    Refresh();
  }
  void SeekToFirst() override {
    map_it_ = impl_->index.begin();
    Refresh();
  }
  void SeekToLast() override {
    map_it_ = impl_->index.empty() ? impl_->index.end()
                                   : std::prev(impl_->index.end());
    Refresh();
  }
  void Next() override {
    if (Valid()) {
      ++map_it_;
      Refresh();
    }
  }
  void Prev() override {
    if (Valid()) {
      map_it_ =
          (map_it_ == impl_->index.begin()) ? impl_->index.end()
                                            : std::prev(map_it_);
      Refresh();
    }
  }
  std::string_view key() const override {
    assert(Valid());
    return map_it_->first;
  }
  std::string_view value() const override {
    assert(Valid());
    return cached_value_;
  }
  Status status() const override { return status_; }

 private:
  void Refresh() {
    status_ = Status::OK();
    cached_value_.clear();
    if (!Valid()) {
      return;
    }
    BatchEffect effect;
    status_ = impl_->BuildEffect(map_it_->second, &effect);
    if (!status_.ok()) {
      return;
    }
    if (effect.kind == WriteBatchWithIndex::ReadResult::kValue) {
      cached_value_ = std::move(effect.value);
    } else if (effect.kind ==
               WriteBatchWithIndex::ReadResult::kMergeOnly) {
      // No baseline is available here; fold as if the base value is absent.
      std::string folded;
      status_ = impl_->FoldOperands(std::nullopt, effect.operands, &folded);
      if (status_.ok()) {
        cached_value_ = std::move(folded);
      }
    }
  }

  const detail::Impl* impl_;
  IndexMap::const_iterator map_it_;
  std::string cached_value_;
  Status status_;
};

// Bidirectional merge of a baseline snapshot iterator with the batch index.
// Every step advances at least one of the two cursors, so runs of consecutive
// tombstones cannot loop forever.
class MergingIteratorImpl final : public Iterator {
 public:
  MergingIteratorImpl(const detail::Impl* impl, std::unique_ptr<Iterator> base)
      : impl_(impl), base_(std::move(base)) {
    batch_it_ = impl_->index.end();
  }

  bool Valid() const override { return valid_; }

  void SeekToFirst() override {
    direction_ = Direction::kForward;
    base_->SeekToFirst();
    batch_it_ = impl_->index.begin();
    batch_valid_ = batch_it_ != impl_->index.end();
    valid_ = true;
    SkipInvisibleForward();
  }

  void SeekToLast() override {
    direction_ = Direction::kReverse;
    base_->SeekToLast();
    if (impl_->index.empty()) {
      batch_it_ = impl_->index.end();
      batch_valid_ = false;
    } else {
      batch_it_ = std::prev(impl_->index.end());
      batch_valid_ = true;
    }
    valid_ = true;
    SkipInvisibleReverse();
  }

  void Seek(std::string_view target) override {
    direction_ = Direction::kForward;
    base_->Seek(target);
    batch_it_ = impl_->index.lower_bound(target);
    batch_valid_ = batch_it_ != impl_->index.end();
    valid_ = true;
    SkipInvisibleForward();
  }

  void SeekForPrev(std::string_view target) override {
    direction_ = Direction::kReverse;
    base_->SeekForPrev(target);
    auto it = impl_->index.upper_bound(target);
    if (it == impl_->index.begin()) {
      batch_it_ = impl_->index.end();
      batch_valid_ = false;
    } else {
      batch_it_ = std::prev(it);
      batch_valid_ = true;
    }
    valid_ = true;
    SkipInvisibleReverse();
  }

  void Next() override {
    if (!valid_) {
      return;
    }
    if (direction_ != Direction::kForward) {
      // Reposition on the current key, then step both sources past it.
      std::string current = key_buf_;
      Seek(current);
      if (!valid_) {
        return;
      }
      AdvanceBothFromCurrentForward(current);
      SkipInvisibleForward();
      return;
    }
    AdvanceBothFromCurrentForward(key_buf_);
    SkipInvisibleForward();
  }

  void Prev() override {
    if (!valid_) {
      return;
    }
    if (direction_ != Direction::kReverse) {
      std::string current = key_buf_;
      SeekForPrev(current);
      if (!valid_) {
        return;
      }
      RetreatBothFromCurrentReverse(current);
      SkipInvisibleReverse();
      return;
    }
    RetreatBothFromCurrentReverse(key_buf_);
    SkipInvisibleReverse();
  }

  std::string_view key() const override {
    assert(valid_);
    return key_buf_;
  }

  std::string_view value() const override {
    assert(valid_);
    return value_buf_;
  }

  Status status() const override {
    if (!status_.ok()) {
      return status_;
    }
    return base_->status();
  }

 private:
  enum class Direction { kForward, kReverse };

  int CompareBatchWithBase() const {
    return batch_it_->first.compare(base_->key());
  }

  void AdvanceBothFromCurrentForward(const std::string& current) {
    if (base_->Valid() && base_->key() == current) {
      base_->Next();
    }
    if (batch_valid_ && batch_it_->first == current) {
      ++batch_it_;
      batch_valid_ = batch_it_ != impl_->index.end();
    }
  }

  void RetreatBothFromCurrentReverse(const std::string& current) {
    if (base_->Valid() && base_->key() == current) {
      base_->Prev();
    }
    if (batch_valid_ && batch_it_->first == current) {
      if (batch_it_ == impl_->index.begin()) {
        batch_it_ = impl_->index.end();
        batch_valid_ = false;
      } else {
        --batch_it_;
        batch_valid_ = true;
      }
    }
  }

  // Forward pass: consume every invisible entry (tombstones and masked base
  // keys) and stop on the smallest visible key from either source.
  void SkipInvisibleForward() {
    status_ = Status::OK();
    while (true) {
      bool base_valid = base_->Valid();
      if (!base_valid && !batch_valid_) {
        valid_ = false;
        return;
      }
      if (!batch_valid_) {
        EmitBaseForward();
        return;
      }
      if (!base_valid) {
        if (!EmitBatchForward()) {
          return;
        }
        continue;
      }
      int cmp = CompareBatchWithBase();
      if (cmp < 0) {
        if (!EmitBatchForward()) {
          return;
        }
      } else if (cmp > 0) {
        EmitBaseForward();
        return;
      } else if (!ResolveSharedKeyForward()) {
        return;
      }
    }
  }

  void EmitBaseForward() {
    key_buf_ = std::string(base_->key());
    value_buf_ = std::string(base_->value());
    valid_ = true;
  }

  // Resolves the current batch-only entry while moving forward. Returns false
  // when the iterator becomes invalid or emits a visible entry.
  bool EmitBatchForward() {
    BatchEffect effect;
    status_ = impl_->BuildEffect(batch_it_->second, &effect);
    if (!status_.ok()) {
      valid_ = false;
      return false;
    }
    std::string key = batch_it_->first;
    ++batch_it_;
    batch_valid_ = batch_it_ != impl_->index.end();

    if (effect.kind == WriteBatchWithIndex::ReadResult::kTombstone) {
      // The base may carry the same key: it is masked and must skip too.
      if (base_->Valid() && base_->key() == key) {
        base_->Next();
      }
      return true;
    }
    if (effect.kind == WriteBatchWithIndex::ReadResult::kValue) {
      key_buf_ = std::move(key);
      value_buf_ = std::move(effect.value);
      if (base_->Valid() && base_->key() == key_buf_) {
        base_->Next();
      }
      valid_ = true;
      return false;
    }
    return EmitMergeOnlyForward(key, effect);
  }

  bool EmitMergeOnlyForward(const std::string& key,
                            const BatchEffect& effect) {
    std::optional<std::string> base_value;
    if (!effect.saw_tombstone && base_->Valid() && base_->key() == key) {
      base_value = std::string(base_->value());
    }
    std::string folded;
    status_ = impl_->FoldOperands(base_value, effect.operands, &folded);
    if (!status_.ok()) {
      valid_ = false;
      return false;
    }
    key_buf_ = key;
    value_buf_ = std::move(folded);
    if (base_->Valid() && base_->key() == key_buf_) {
      base_->Next();
    }
    valid_ = true;
    return false;
  }

  // Handles a key present in both sources: the batch entry always wins.
  bool ResolveSharedKeyForward() {
    BatchEffect effect;
    status_ = impl_->BuildEffect(batch_it_->second, &effect);
    if (!status_.ok()) {
      valid_ = false;
      return false;
    }
    std::string shared = batch_it_->first;
    std::optional<std::string> base_value;
    if (effect.kind == WriteBatchWithIndex::ReadResult::kMergeOnly &&
        !effect.saw_tombstone && base_->Valid() &&
        base_->key() == shared) {
      base_value = std::string(base_->value());
    }
    ++batch_it_;
    batch_valid_ = batch_it_ != impl_->index.end();
    base_->Next();  // the base copy of this key is always masked

    if (effect.kind == WriteBatchWithIndex::ReadResult::kTombstone) {
      return true;
    }
    if (effect.kind == WriteBatchWithIndex::ReadResult::kValue) {
      key_buf_ = std::move(shared);
      value_buf_ = std::move(effect.value);
      valid_ = true;
      return false;
    }
    std::string folded;
    status_ = impl_->FoldOperands(base_value, effect.operands, &folded);
    if (!status_.ok()) {
      valid_ = false;
      return false;
    }
    key_buf_ = std::move(shared);
    value_buf_ = std::move(folded);
    valid_ = true;
    return false;
  }

  // Reverse pass, mirroring SkipInvisibleForward.
  void SkipInvisibleReverse() {
    status_ = Status::OK();
    while (true) {
      bool base_valid = base_->Valid();
      if (!base_valid && !batch_valid_) {
        valid_ = false;
        return;
      }
      if (!batch_valid_) {
        EmitBaseReverse();
        return;
      }
      if (!base_valid) {
        if (!EmitBatchReverse()) {
          return;
        }
        continue;
      }
      int cmp = CompareBatchWithBase();
      if (cmp > 0) {
        if (!EmitBatchReverse()) {
          return;
        }
      } else if (cmp < 0) {
        EmitBaseReverse();
        return;
      } else if (!ResolveSharedKeyReverse()) {
        return;
      }
    }
  }

  void EmitBaseReverse() {
    key_buf_ = std::string(base_->key());
    value_buf_ = std::string(base_->value());
    valid_ = true;
  }

  bool EmitBatchReverse() {
    BatchEffect effect;
    status_ = impl_->BuildEffect(batch_it_->second, &effect);
    if (!status_.ok()) {
      valid_ = false;
      return false;
    }
    std::string key = batch_it_->first;
    if (batch_it_ == impl_->index.begin()) {
      batch_it_ = impl_->index.end();
      batch_valid_ = false;
    } else {
      --batch_it_;
      batch_valid_ = true;
    }

    if (effect.kind == WriteBatchWithIndex::ReadResult::kTombstone) {
      if (base_->Valid() && base_->key() == key) {
        base_->Prev();
      }
      return true;
    }
    if (effect.kind == WriteBatchWithIndex::ReadResult::kValue) {
      key_buf_ = std::move(key);
      value_buf_ = std::move(effect.value);
      if (base_->Valid() && base_->key() == key_buf_) {
        base_->Prev();
      }
      valid_ = true;
      return false;
    }
    return EmitMergeOnlyReverse(key, effect);
  }

  bool EmitMergeOnlyReverse(const std::string& key,
                            const BatchEffect& effect) {
    std::optional<std::string> base_value;
    if (!effect.saw_tombstone && base_->Valid() && base_->key() == key) {
      base_value = std::string(base_->value());
    }
    std::string folded;
    status_ = impl_->FoldOperands(base_value, effect.operands, &folded);
    if (!status_.ok()) {
      valid_ = false;
      return false;
    }
    key_buf_ = key;
    value_buf_ = std::move(folded);
    if (base_->Valid() && base_->key() == key_buf_) {
      base_->Prev();
    }
    valid_ = true;
    return false;
  }

  bool ResolveSharedKeyReverse() {
    BatchEffect effect;
    status_ = impl_->BuildEffect(batch_it_->second, &effect);
    if (!status_.ok()) {
      valid_ = false;
      return false;
    }
    std::string shared = batch_it_->first;
    std::optional<std::string> base_value;
    if (effect.kind == WriteBatchWithIndex::ReadResult::kMergeOnly &&
        !effect.saw_tombstone && base_->Valid() &&
        base_->key() == shared) {
      base_value = std::string(base_->value());
    }
    if (batch_it_ == impl_->index.begin()) {
      batch_it_ = impl_->index.end();
      batch_valid_ = false;
    } else {
      --batch_it_;
      batch_valid_ = true;
    }
    base_->Prev();  // the base copy is always masked

    if (effect.kind == WriteBatchWithIndex::ReadResult::kTombstone) {
      return true;
    }
    if (effect.kind == WriteBatchWithIndex::ReadResult::kValue) {
      key_buf_ = std::move(shared);
      value_buf_ = std::move(effect.value);
      valid_ = true;
      return false;
    }
    std::string folded;
    status_ = impl_->FoldOperands(base_value, effect.operands, &folded);
    if (!status_.ok()) {
      valid_ = false;
      return false;
    }
    key_buf_ = std::move(shared);
    value_buf_ = std::move(folded);
    valid_ = true;
    return false;
  }

  const detail::Impl* impl_;
  std::unique_ptr<Iterator> base_;
  IndexMap::const_iterator batch_it_;
  bool batch_valid_ = false;
  bool valid_ = false;
  Direction direction_ = Direction::kForward;
  std::string key_buf_;
  std::string value_buf_;
  Status status_;
};

class StringAppendOperatorImpl final : public MergeOperator {
 public:
  const char* Name() const override { return "wbwi.StringAppendOperator"; }
  bool FullMergeV2(std::string_view existing_value, bool existing_base,
                   const std::string_view* operands, size_t num_operands,
                   std::string* result, std::string*) const override {
    result->clear();
    if (existing_base) {
      result->append(existing_value.data(), existing_value.size());
    }
    for (size_t i = 0; i < num_operands; ++i) {
      result->append(operands[i].data(), operands[i].size());
    }
    return true;
  }
};

bool ParseUInt64Decimal(std::string_view input, uint64_t* out) {
  if (input.empty()) {
    return false;
  }
  uint64_t value = 0;
  for (char raw : input) {
    if (raw < '0' || raw > '9') {
      return false;
    }
    uint64_t digit = static_cast<uint64_t>(raw - '0');
    if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10U) {
      return false;
    }
    value = value * 10U + digit;
  }
  *out = value;
  return true;
}

class UInt64AddOperatorImpl final : public MergeOperator {
 public:
  const char* Name() const override { return "wbwi.UInt64AddOperator"; }
  bool FullMergeV2(std::string_view existing_value, bool existing_base,
                   const std::string_view* operands, size_t num_operands,
                   std::string* result,
                   std::string* error) const override {
    uint64_t sum = 0;
    if (existing_base) {
      if (!ParseUInt64Decimal(existing_value, &sum)) {
        *error = "invalid uint64 base value";
        return false;
      }
    }
    for (size_t i = 0; i < num_operands; ++i) {
      uint64_t operand = 0;
      if (!ParseUInt64Decimal(operands[i], &operand)) {
        *error = "invalid uint64 merge operand";
        return false;
      }
      if (sum > std::numeric_limits<uint64_t>::max() - operand) {
        *error = "uint64 overflow";
        return false;
      }
      sum += operand;
    }
    *result = std::to_string(sum);
    return true;
  }
};

}  // namespace

const MergeOperator* StringAppendOperator() {
  static const StringAppendOperatorImpl instance;
  return &instance;
}

const MergeOperator* UInt64AddOperator() {
  static const UInt64AddOperatorImpl instance;
  return &instance;
}

WriteBatchWithIndex::WriteBatchWithIndex(
    const MergeOperator* merge_operator, bool overwrite_key)
    : impl_(std::make_unique<detail::Impl>()) {
  impl_->merge_operator = merge_operator;
  impl_->overwrite_key = overwrite_key;
  impl_->InitRep();
}

WriteBatchWithIndex::~WriteBatchWithIndex() = default;
WriteBatchWithIndex::WriteBatchWithIndex(WriteBatchWithIndex&&) noexcept =
    default;
WriteBatchWithIndex& WriteBatchWithIndex::operator=(
    WriteBatchWithIndex&&) noexcept = default;

Status WriteBatchWithIndex::Put(std::string_view key,
                                std::string_view value) {
  return impl_->Append(ValueType::kValue, key, value);
}

Status WriteBatchWithIndex::Delete(std::string_view key) {
  return impl_->Append(ValueType::kDeletion, key, std::string_view());
}

Status WriteBatchWithIndex::SingleDelete(std::string_view key) {
  return impl_->Append(ValueType::kSingleDeletion, key, std::string_view());
}

Status WriteBatchWithIndex::Merge(std::string_view key,
                                  std::string_view value) {
  return impl_->Append(ValueType::kMerge, key, value);
}

void WriteBatchWithIndex::SetSavePoint() {
  impl_->save_points.push_back(SavePointInternal{
      impl_->rep.size(), static_cast<size_t>(impl_->count), {}});
}

Status WriteBatchWithIndex::RollbackToSavePoint() {
  if (impl_->save_points.empty()) {
    return Status::InvalidArgument("no save point to roll back to");
  }
  SavePointInternal target = std::move(impl_->save_points.back());
  impl_->save_points.pop_back();

  // Restore every key touched after the save point to its exact historical
  // index state; keys that did not exist are erased so no ghost remains.
  for (const auto& touched : target.first_snapshot) {
    if (touched.second.empty()) {
      impl_->index.erase(touched.first);
    } else {
      impl_->index[touched.first].entries = touched.second;
    }
  }
  impl_->rep.resize(target.rep_size);
  impl_->count = static_cast<uint32_t>(target.count);
  impl_->UpdateHeaderCount();
  return Status::OK();
}

Status WriteBatchWithIndex::PopSavePoint() {
  if (impl_->save_points.empty()) {
    return Status::InvalidArgument("no save point to pop");
  }
  SavePointInternal inner = std::move(impl_->save_points.back());
  impl_->save_points.pop_back();
  if (!impl_->save_points.empty()) {
    // Merge the inner change log into the still-active outer save point,
    // keeping the snapshot observed before the outer point's first touch.
    SavePointInternal& outer = impl_->save_points.back();
    for (auto& item : inner.first_snapshot) {
      outer.first_snapshot.emplace(std::move(item.first),
                                   std::move(item.second));
    }
  }
  return Status::OK();
}

bool WriteBatchWithIndex::HasSavePoint() const {
  return !impl_->save_points.empty();
}

void WriteBatchWithIndex::Clear() {
  impl_->save_points.clear();
  impl_->index.clear();
  impl_->InitRep();
}

size_t WriteBatchWithIndex::Count() const {
  return static_cast<size_t>(impl_->count);
}

size_t WriteBatchWithIndex::DataSize() const { return impl_->rep.size(); }

bool WriteBatchWithIndex::OverwriteKey() const {
  return impl_->overwrite_key;
}

const MergeOperator* WriteBatchWithIndex::GetMergeOperator() const {
  return impl_->merge_operator;
}

WriteBatchWithIndex::ReadResult WriteBatchWithIndex::GetFromBatch(
    std::string_view key, std::string* value) const {
  auto map_it = impl_->index.find(key);
  if (map_it == impl_->index.end()) {
    return ReadResult::kNotFound;
  }
  BatchEffect effect;
  Status status = impl_->BuildEffect(map_it->second, &effect);
  if (!status.ok()) {
    return ReadResult::kNotFound;
  }
  if (effect.kind == ReadResult::kValue && value != nullptr) {
    *value = std::move(effect.value);
  }
  return effect.kind;
}

Status WriteBatchWithIndex::GetFromBatchAndDB(const KeyValueStore& db,
                                              std::string_view key,
                                              std::string* value) const {
  auto map_it = impl_->index.find(key);
  if (map_it == impl_->index.end()) {
    return db.Get(key, value);
  }
  BatchEffect effect;
  Status status = impl_->BuildEffect(map_it->second, &effect);
  if (!status.ok()) {
    return status;
  }
  switch (effect.kind) {
    case ReadResult::kNotFound:
      return db.Get(key, value);
    case ReadResult::kTombstone:
      return Status::NotFound("key deleted in batch");
    case ReadResult::kValue:
      if (value != nullptr) {
        *value = std::move(effect.value);
      }
      return Status::OK();
    case ReadResult::kMergeOnly: {
      std::optional<std::string> base_value;
      // A tombstone earlier in the batch already masked the baseline value.
      if (!effect.saw_tombstone) {
        std::string base;
        Status base_status = db.Get(key, &base);
        if (base_status.ok()) {
          base_value = std::move(base);
        } else if (!base_status.IsNotFound()) {
          return base_status;
        }
      }
      std::string folded;
      status = impl_->FoldOperands(base_value, effect.operands, &folded);
      if (!status.ok()) {
        return status;
      }
      if (value != nullptr) {
        *value = std::move(folded);
      }
      return Status::OK();
    }
  }
  return Status::Corruption("unreachable batch read result");
}

std::unique_ptr<Iterator> WriteBatchWithIndex::NewIterator() const {
  return std::make_unique<BatchIteratorImpl>(impl_.get());
}

std::unique_ptr<Iterator> WriteBatchWithIndex::NewIteratorWithBase(
    std::unique_ptr<Iterator> base) const {
  return std::make_unique<MergingIteratorImpl>(impl_.get(), std::move(base));
}

}  // namespace wbwi
