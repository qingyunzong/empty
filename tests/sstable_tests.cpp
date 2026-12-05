#include "sstable/block.h"
#include "sstable/footer.h"
#include "sstable/separator.h"
#include "sstable/table.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace sstable;

namespace {

using KeyValue = std::pair<std::string, std::string>;

int g_failures = 0;
int g_checks = 0;
std::string g_current_test;

void ReportCheckFailure(const char* file, int line, const std::string& expression) {
  ++g_failures;
  std::cerr << "CHECK FAILED: " << g_current_test << ' ' << file << ':' << line
            << " in " << expression << '\n';
}

#define CHECK(condition)                                                       \
  do {                                                                         \
    ++g_checks;                                                                \
    if (!(condition)) {                                                        \
      ReportCheckFailure(__FILE__, __LINE__, #condition);                     \
    }                                                                          \
  } while (0)

template <typename Left, typename Right>
void CheckEqual(const Left& left, const Right& right, const char* file,
                int line, const std::string& expression) {
  ++g_checks;
  if (!(left == right)) {
    ++g_failures;
    std::cerr << "CHECK_EQ FAILED: " << g_current_test << ' ' << file << ':'
              << line << " in " << expression << '\n';
  }
}

#define CHECK_EQ(left, right)                                                   \
  CheckEqual((left), (right), __FILE__, __LINE__, #left " == " #right)

void RequireStatus(const Status& status) {
  if (!status.ok()) {
    throw std::runtime_error("required operation failed: " +
                             status.ToString());
  }
}

template <typename T>
T TakeOrThrow(Result<T> result) {
  if (!result.ok()) {
    throw std::runtime_error("required result failed: " +
                             result.status().ToString());
  }
  return result.Take();
}

bool SameBytes(ByteSlice actual, const std::string& expected) {
  return actual.size() == expected.size() &&
         std::memcmp(actual.data(), expected.data(), expected.size()) == 0;
}

std::string MakeOneByteEntry(char key, char value) {
  std::string entry;
  entry.push_back('\x00');
  entry.push_back('\x01');
  entry.push_back('\x01');
  entry.push_back(key);
  entry.push_back(value);
  return entry;
}

bool ByteLess(const std::string& left, const std::string& right) {
  return CompareBytes(left, right) < 0;
}

std::string RandomByteString(std::mt19937_64& rng, size_t max_length) {
  const size_t length = static_cast<size_t>(rng() % (max_length + 1));
  std::string result(length, '\0');
  for (char& byte : result) {
    byte = static_cast<char>(rng() & 0xffU);
  }
  return result;
}

std::string MakeRandomTarget(const std::vector<std::string>& keys,
                             std::mt19937_64& rng) {
  const uint64_t mode = rng() % 3;
  if (mode < 2 && !keys.empty()) {
    std::string target =
        keys[static_cast<size_t>(rng() % keys.size())];
    const uint64_t mutation = rng() % 3;
    if (mutation == 0 && !target.empty()) {
      const size_t position =
          static_cast<size_t>(rng() % target.size());
      target[position] =
          static_cast<char>(static_cast<unsigned char>(target[position]) ^
                            (1U << static_cast<unsigned>(rng() % 8)));
    } else if (mutation == 1 && !target.empty()) {
      target.resize(target.size() - 1);
    } else {
      target.push_back(static_cast<char>(rng() & 0xffU));
    }
    return target;
  }
  return RandomByteString(rng, 24);
}

std::vector<KeyValue> MakeCommonPrefixKeys(size_t count) {
  std::vector<KeyValue> result;
  result.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    std::string key;
    key.push_back('\x00');
    key += "common-prefix-with-binary-";
    key.push_back('\x00');
    std::string digits = std::to_string(i);
    if (digits.size() < 8) {
      digits.insert(0, 8 - digits.size(), '0');
    }
    key += digits;
    key.push_back(static_cast<char>((i * 131U + 17U) & 0xffU));

    std::string value = "value:";
    value += digits;
    value.push_back('\x01');
    value.push_back(static_cast<char>((i * 73U + 3U) & 0xffU));
    result.emplace_back(std::move(key), std::move(value));
  }
  return result;
}

void RunTest(const std::string& name, const std::function<void()>& test) {
  g_current_test = name;
  std::cout << "[ RUN      ] " << name << '\n';
  try {
    test();
  } catch (const std::exception& error) {
    ++g_failures;
    std::cerr << "TEST EXCEPTION: " << name << ": " << error.what() << '\n';
  }
  std::cout << "[ DONE     ] " << name << '\n';
}

void TestRawBlockEncoding() {
  BlockBuilder builder(2);
  RequireStatus(builder.Add("a", "v"));
  RequireStatus(builder.Add("b", "v"));
  RequireStatus(builder.Add("c", "v"));
  RequireStatus(builder.Finish());

  std::string expected;
  expected += MakeOneByteEntry('a', 'v');
  expected += MakeOneByteEntry('b', 'v');
  expected += MakeOneByteEntry('c', 'v');
  AppendFixed32LE(&expected, 0);
  AppendFixed32LE(&expected, 10);
  AppendFixed32LE(&expected, 2);
  CHECK_EQ(builder.bytes().size(), expected.size());
  CHECK(builder.bytes() == expected);

  Block block = TakeOrThrow(Block::Parse(builder.bytes()));
  CHECK_EQ(block.num_restarts(), 2U);
  CHECK_EQ(block.restart_offset(0), 0U);
  CHECK_EQ(block.restart_offset(1), 10U);
  CHECK_EQ(block.restart_array_offset(), 15U);

  BlockIterator iterator = block.NewIterator();
  iterator.SeekToFirst();
  CHECK(iterator.Valid());
  CHECK(SameBytes(iterator.key(), "a"));
  iterator.Next();
  CHECK(SameBytes(iterator.key(), "b"));
  iterator.Next();
  CHECK(SameBytes(iterator.key(), "c"));
  iterator.Next();
  CHECK(!iterator.Valid());
  CHECK(iterator.status().ok());
}

void TestCrc32cKnownVectors() {
  CHECK_EQ(Crc32c(ByteSlice()), 0U);
  CHECK_EQ(Crc32c("123456789"), 0xe3069283U);
  const std::string binary = std::string("\x00\x01\xff\xfe", 4);
  CHECK_EQ(Crc32c(binary), Crc32c(binary));
  CHECK(Crc32c("different") != Crc32c(binary));
}

void TestEmptyAndBinarySpecialBlock() {
  const std::vector<KeyValue> keys = {
      {"", "empty"},
      {std::string("\x00", 1), "zero"},
      {std::string("\x00\x00", 2), "double-zero"},
      {std::string("\x00\xff", 2), "zero-ff"},
      {std::string("\xff", 1), "ff"},
      {std::string("\xff\x00", 2), "ff-zero"},
      {std::string("\xff\xff", 2), "ff-ff"},
  };
  for (int interval : {1, 2, 4, 16}) {
    BlockBuilder builder(interval);
    for (const KeyValue& entry : keys) {
      RequireStatus(builder.Add(entry.first, entry.second));
    }
    RequireStatus(builder.Finish());
    Block block = TakeOrThrow(Block::Parse(builder.bytes()));

    BlockIterator iterator = block.NewIterator();
    iterator.SeekToFirst();
    size_t index = 0;
    while (iterator.Valid()) {
      CHECK(SameBytes(iterator.key(), keys[index].first));
      CHECK(SameBytes(iterator.value(), keys[index].second));
      ++index;
      iterator.Next();
    }
    CHECK_EQ(index, keys.size());

    const std::string zero_ff = std::string("\x00\xff", 2);
    const std::string one_byte = std::string("\x01", 1);
    const std::string zero_byte = std::string("\x00", 1);
    const std::string zero_zero = std::string("\x00\x00", 2);
    iterator.SeekForPrev(zero_ff);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), zero_ff));
    iterator.SeekForPrev(one_byte);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), zero_ff));
    iterator.SeekForPrev(zero_byte);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), zero_byte));
    iterator.SeekForPrev(zero_zero);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), zero_zero));
  }
}

void TestBlockBidirectionalConsistency(const std::vector<KeyValue>& entries,
                                      int restart_interval, uint64_t seed) {
  std::vector<std::string> keys;
  keys.reserve(entries.size());
  for (const KeyValue& entry : entries) keys.push_back(entry.first);

  BlockBuilder builder(restart_interval);
  for (const KeyValue& entry : entries) {
    RequireStatus(builder.Add(entry.first, entry.second));
  }
  RequireStatus(builder.Finish());
  Block block = TakeOrThrow(Block::Parse(builder.bytes()));

  BlockIterator iterator = block.NewIterator();
  iterator.SeekToFirst();
  size_t forward_index = 0;
  while (iterator.Valid()) {
    CHECK(iterator.status().ok());
    CHECK(SameBytes(iterator.key(), entries[forward_index].first));
    CHECK(SameBytes(iterator.value(), entries[forward_index].second));
    ++forward_index;
    iterator.Next();
  }
  CHECK(iterator.status().ok());
  CHECK_EQ(forward_index, entries.size());

  iterator.SeekToLast();
  size_t reverse_index = entries.size();
  while (iterator.Valid()) {
    --reverse_index;
    CHECK(SameBytes(iterator.key(), entries[reverse_index].first));
    CHECK(SameBytes(iterator.value(), entries[reverse_index].second));
    iterator.Prev();
  }
  CHECK_EQ(reverse_index, 0U);
  CHECK(iterator.status().ok());

  for (size_t i = 0; i < entries.size(); ++i) {
    iterator.Seek(entries[i].first);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), entries[i].first));
    CHECK(SameBytes(iterator.value(), entries[i].second));

    iterator.SeekForPrev(entries[i].first);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), entries[i].first));

    iterator.Seek(entries[i].first);
    iterator.Prev();
    if (i == 0) {
      CHECK(!iterator.Valid());
    } else {
      CHECK(iterator.Valid());
      CHECK(SameBytes(iterator.key(), entries[i - 1].first));
    }

    iterator.Seek(entries[i].first);
    iterator.Next();
    if (i + 1 == entries.size()) {
      CHECK(!iterator.Valid());
    } else {
      CHECK(iterator.Valid());
      CHECK(SameBytes(iterator.key(), entries[i + 1].first));
    }
  }

  std::mt19937_64 rng(seed);
  for (int trial = 0; trial < 700; ++trial) {
    const std::string target = MakeRandomTarget(keys, rng);

    iterator.Seek(target);
    const auto lower =
        std::lower_bound(keys.begin(), keys.end(), target, ByteLess);
    const size_t lower_index = static_cast<size_t>(lower - keys.begin());
    if (lower_index == keys.size()) {
      CHECK(!iterator.Valid());
    } else {
      CHECK(iterator.Valid());
      CHECK(SameBytes(iterator.key(), keys[lower_index]));
    }
    CHECK(iterator.status().ok());

    iterator.SeekForPrev(target);
    const auto upper =
        std::upper_bound(keys.begin(), keys.end(), target, ByteLess);
    if (upper == keys.begin()) {
      CHECK(!iterator.Valid());
    } else {
      const size_t previous_index =
          static_cast<size_t>(upper - keys.begin()) - 1;
      CHECK(iterator.Valid());
      CHECK(SameBytes(iterator.key(), keys[previous_index]));
      CHECK(SameBytes(iterator.value(), entries[previous_index].second));
    }
    CHECK(iterator.status().ok());
  }
}

std::vector<std::string> EnumerateShortStrings(size_t max_length,
                                              const std::vector<unsigned char>& alphabet) {
  std::vector<std::string> result;
  std::string candidate;
  std::function<void(size_t)> generate = [&](size_t length) {
    if (candidate.size() == length) {
      result.push_back(candidate);
      return;
    }
    for (unsigned char symbol : alphabet) {
      candidate.push_back(static_cast<char>(symbol));
      generate(length);
      candidate.pop_back();
    }
  };
  for (size_t length = 0; length <= max_length; ++length) generate(length);
  return result;
}

std::string BruteShortestSeparator(const std::string& left,
                                  const std::string& right,
                                  const std::vector<std::string>& candidates) {
  for (const std::string& candidate : candidates) {
    if (CompareBytes(candidate, left) >= 0 &&
        CompareBytes(candidate, right) < 0) {
      return candidate;
    }
  }
  return {};
}

void TestSeparatorOptimization() {
  CHECK(FindShortestSeparator("abcdef", "abczzz") == "abce");
  CHECK(FindShortestSeparator(std::string("\x00\x00", 2),
                              std::string("\x01", 1)) ==
        std::string("\x00\x00", 2));
  CHECK(FindShortestSeparator(std::string("\x00\xfe\xff", 3),
                              std::string("\x01", 1)) ==
        std::string("\x00\xff", 2));
  CHECK(FindShortestSeparator("abc", "abcd") == "abc");
  CHECK(FindShortSuccessor("abc") == "b");
  CHECK(FindShortSuccessor(std::string("\xff\x00", 2)) ==
        std::string("\xff\x01", 2));
  CHECK(FindShortSuccessor(std::string("\xff\xff", 2)) ==
        std::string("\xff\xff\x00", 3));
  CHECK(FindShortSuccessor("") == std::string("\x00", 1));

  std::mt19937_64 rng(0x5EED1234ULL);
  for (int trial = 0; trial < 10000; ++trial) {
    std::string left;
    std::string right;
    do {
      left = RandomByteString(rng, 10);
      right = RandomByteString(rng, 10);
    } while (CompareBytes(left, right) >= 0);
    const std::string separator = FindShortestSeparator(left, right);
    CHECK(CompareBytes(separator, left) >= 0);
    CHECK(CompareBytes(separator, right) < 0);
    CHECK(separator.size() <= left.size());
  }

  const std::vector<unsigned char> input_alphabet = {0x00, 0x01, 0x02, 0xff};
  const std::vector<unsigned char> search_alphabet = {
      0x00, 0x01, 0x02, 0x03, 0xff};
  const std::vector<std::string> input_keys =
      EnumerateShortStrings(4, input_alphabet);
  const std::vector<std::string> candidates =
      EnumerateShortStrings(4, search_alphabet);

  size_t checked_pairs = 0;
  for (const std::string& left : input_keys) {
    for (const std::string& right : input_keys) {
      if (CompareBytes(left, right) >= 0) continue;
      const std::string actual = FindShortestSeparator(left, right);
      const std::string expected =
          BruteShortestSeparator(left, right, candidates);
      CHECK(!expected.empty() || actual.empty());
      CHECK_EQ(actual.size(), expected.size());
      CHECK(CompareBytes(actual, left) >= 0);
      CHECK(CompareBytes(actual, right) < 0);
      ++checked_pairs;
    }
  }
  CHECK(checked_pairs > 1000);
}

void ExpectSingleByteCorruption(const std::string& original, size_t offset,
                               const std::string& label) {
  CHECK(offset < original.size());
  std::string corrupted = original;
  corrupted[offset] =
      static_cast<char>(static_cast<unsigned char>(corrupted[offset]) ^ 0x01U);

  Result<TableReader> open_result = TableReader::Open(corrupted);
  if (!open_result.ok()) {
    CHECK_EQ(open_result.status().code(), StatusCode::Corruption);
    std::cout << "corruption intercepted at open: " << label << '\n';
    return;
  }

  TableReader reader = open_result.Take();
  TableIterator iterator = reader.NewIterator();
  iterator.SeekToFirst();
  while (iterator.Valid()) {
    iterator.Next();
    if (!iterator.status().ok()) break;
  }

  CHECK(!iterator.status().ok());
  CHECK_EQ(iterator.status().code(), StatusCode::Corruption);
  std::cout << "corruption intercepted during scan: " << label << '\n';
}

void TestTwoLevelPartitionedTable() {
  const std::vector<KeyValue> entries = MakeCommonPrefixKeys(6000);
  std::vector<std::string> keys;
  keys.reserve(entries.size());
  for (const KeyValue& entry : entries) keys.push_back(entry.first);

  TableOptions options;
  options.restart_interval = 8;
  options.data_block_size = 320;
  options.index_block_size = 96;

  TableBuilder builder(options);
  for (const KeyValue& entry : entries) {
    RequireStatus(builder.Add(entry.first, entry.second));
  }
  const std::string table_bytes = TakeOrThrow(builder.Finish());

  TableReader reader = TakeOrThrow(TableReader::Open(table_bytes));
  const Footer& footer = reader.footer();
  CHECK(footer.index_partition_count > 10);
  CHECK_EQ(reader.partition_handles().size(),
           static_cast<size_t>(footer.index_partition_count));
  CHECK(footer.data_block_count > 10);
  std::cout << "table blocks: data=" << footer.data_block_count
            << " index_partitions=" << footer.index_partition_count << '\n';

  TableIterator iterator = reader.NewIterator();
  iterator.SeekToFirst();
  size_t index = 0;
  while (iterator.Valid()) {
    CHECK(iterator.status().ok());
    CHECK(SameBytes(iterator.key(), entries[index].first));
    CHECK(SameBytes(iterator.value(), entries[index].second));
    ++index;
    iterator.Next();
  }
  CHECK(iterator.status().ok());
  CHECK_EQ(index, entries.size());

  iterator.SeekToLast();
  index = entries.size();
  while (iterator.Valid()) {
    --index;
    CHECK(SameBytes(iterator.key(), entries[index].first));
    CHECK(SameBytes(iterator.value(), entries[index].second));
    iterator.Prev();
  }
  CHECK_EQ(index, 0U);
  CHECK(iterator.status().ok());

  for (size_t i = 0; i < entries.size(); ++i) {
    std::string value;
    Status get_status = reader.Get(keys[i], &value);
    RequireStatus(get_status);
    CHECK_EQ(value, entries[i].second);

    iterator.Seek(keys[i]);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), keys[i]));

    iterator.SeekForPrev(keys[i]);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), keys[i]));
  }

  const size_t anchors[] = {0, keys.size() / 4, keys.size() / 2,
                            (keys.size() * 3) / 4, keys.size() - 1};
  for (size_t anchor : anchors) {
    iterator.Seek(keys[anchor]);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), keys[anchor]));
    iterator.SeekForPrev(keys[anchor]);
    CHECK(iterator.Valid());
    CHECK(SameBytes(iterator.key(), keys[anchor]));
  }

  std::mt19937_64 rng(0xABCDEFULL);
  for (int trial = 0; trial < 1200; ++trial) {
    const std::string target = MakeRandomTarget(keys, rng);

    iterator.Seek(target);
    const auto lower =
        std::lower_bound(keys.begin(), keys.end(), target, ByteLess);
    const size_t lower_index = static_cast<size_t>(lower - keys.begin());
    if (lower_index == keys.size()) {
      CHECK(!iterator.Valid());
    } else {
      CHECK(iterator.Valid());
      CHECK(SameBytes(iterator.key(), keys[lower_index]));
    }
    CHECK(iterator.status().ok());

    iterator.SeekForPrev(target);
    const auto upper =
        std::upper_bound(keys.begin(), keys.end(), target, ByteLess);
    if (upper == keys.begin()) {
      CHECK(!iterator.Valid());
    } else {
      const size_t previous_index =
          static_cast<size_t>(upper - keys.begin()) - 1;
      CHECK(iterator.Valid());
      CHECK(SameBytes(iterator.key(), keys[previous_index]));
    }
    CHECK(iterator.status().ok());
  }

  const size_t footer_offset = table_bytes.size() - kFooterSize;
  const std::vector<BlockHandle>& partitions = reader.partition_handles();
  ExpectSingleByteCorruption(table_bytes, 16, "first data block payload");
  ExpectSingleByteCorruption(table_bytes,
                             partitions[partitions.size() / 2].offset + 8,
                             "middle index partition payload");
  ExpectSingleByteCorruption(table_bytes, partitions.back().offset + 8,
                             "last index partition payload");
  ExpectSingleByteCorruption(table_bytes, footer.top_index_offset + 8,
                             "top index payload");
  ExpectSingleByteCorruption(
      table_bytes,
      footer.top_index_offset + footer.top_index_size + 1,
      "top index CRC trailer");
  ExpectSingleByteCorruption(table_bytes, footer_offset + 64,
                             "footer reserved checksum-covered bytes");
  ExpectSingleByteCorruption(table_bytes, footer_offset, "footer magic");
}

void TestEmptyTable() {
  TableBuilder builder;
  RequireStatus(builder.Add("", "only-value"));
  const std::string bytes = TakeOrThrow(builder.Finish());
  TableReader reader = TakeOrThrow(TableReader::Open(bytes));

  TableIterator iterator = reader.NewIterator();
  iterator.SeekToFirst();
  CHECK(iterator.Valid());
  CHECK(iterator.key().empty());
  CHECK(SameBytes(iterator.value(), "only-value"));
  iterator.Next();
  CHECK(!iterator.Valid());

  iterator.SeekForPrev("");
  CHECK(iterator.Valid());
  CHECK(iterator.key().empty());

  std::string value;
  RequireStatus(reader.Get("", &value));
  CHECK_EQ(value, std::string("only-value"));
}

void TestConfigurableIndexBlockSize() {
  const std::vector<KeyValue> entries = MakeCommonPrefixKeys(800);
  std::vector<std::string> keys;
  keys.reserve(entries.size());
  for (const KeyValue& entry : entries) keys.push_back(entry.first);

  auto build_table = [&](size_t index_block_size, size_t data_block_size,
                         int restart_interval) {
    TableOptions options;
    options.restart_interval = restart_interval;
    options.data_block_size = data_block_size;
    options.index_block_size = index_block_size;
    TableBuilder builder(options);
    for (const KeyValue& entry : entries) {
      RequireStatus(builder.Add(entry.first, entry.second));
    }
    return TakeOrThrow(builder.Finish());
  };

  const std::string tiny_index_bytes = build_table(1, 256, 4);
  TableReader tiny_reader = TakeOrThrow(TableReader::Open(tiny_index_bytes));
  CHECK(tiny_reader.footer().data_block_count > 10);
  CHECK_EQ(tiny_reader.footer().index_partition_count,
           tiny_reader.footer().data_block_count);

  TableIterator tiny_iterator = tiny_reader.NewIterator();
  tiny_iterator.SeekToFirst();
  size_t index = 0;
  while (tiny_iterator.Valid()) {
    CHECK(SameBytes(tiny_iterator.key(), entries[index].first));
    ++index;
    tiny_iterator.Next();
  }
  CHECK_EQ(index, entries.size());
  CHECK(tiny_iterator.status().ok());

  tiny_iterator.SeekToLast();
  index = entries.size();
  while (tiny_iterator.Valid()) {
    --index;
    CHECK(SameBytes(tiny_iterator.key(), entries[index].first));
    tiny_iterator.Prev();
  }
  CHECK_EQ(index, 0U);

  for (size_t anchor : {size_t(0), size_t(123), size_t(400),
                        size_t(777), entries.size() - 1}) {
    tiny_iterator.Seek(keys[anchor]);
    CHECK(tiny_iterator.Valid());
    CHECK(SameBytes(tiny_iterator.key(), keys[anchor]));
    tiny_iterator.SeekForPrev(keys[anchor]);
    CHECK(tiny_iterator.Valid());
    CHECK(SameBytes(tiny_iterator.key(), keys[anchor]));
  }

  const std::string large_index_bytes = build_table(1'000'000, 4096, 16);
  TableReader large_reader = TakeOrThrow(TableReader::Open(large_index_bytes));
  CHECK_EQ(large_reader.footer().index_partition_count, 1U);
  TableIterator large_iterator = large_reader.NewIterator();
  large_iterator.SeekToFirst();
  index = 0;
  while (large_iterator.Valid()) {
    CHECK(SameBytes(large_iterator.key(), entries[index].first));
    ++index;
    large_iterator.Next();
  }
  CHECK_EQ(index, entries.size());
  CHECK(large_iterator.status().ok());
}

}  // namespace

int main() {
  const std::vector<KeyValue> common_keys = MakeCommonPrefixKeys(12000);

  RunTest("raw-varint-restart-layout", TestRawBlockEncoding);
  RunTest("crc32c-known-vectors", TestCrc32cKnownVectors);
  RunTest("binary-special-block", TestEmptyAndBinarySpecialBlock);
  RunTest("separator-shortest-invariants", TestSeparatorOptimization);
  RunTest("common-prefix-block-interval-1", [&] {
    TestBlockBidirectionalConsistency(common_keys, 1, 101);
  });
  RunTest("common-prefix-block-interval-2", [&] {
    TestBlockBidirectionalConsistency(common_keys, 2, 202);
  });
  RunTest("common-prefix-block-interval-16", [&] {
    TestBlockBidirectionalConsistency(common_keys, 16, 303);
  });
  RunTest("common-prefix-block-interval-17", [&] {
    TestBlockBidirectionalConsistency(common_keys, 17, 404);
  });
  RunTest("two-level-partitioned-table", TestTwoLevelPartitionedTable);
  RunTest("configurable-index-block-size", TestConfigurableIndexBlockSize);
  RunTest("empty-key-table", TestEmptyTable);

  std::cout << "\nChecks: " << g_checks << ", failures: " << g_failures << '\n';
  return g_failures == 0 ? 0 : 1;
}
