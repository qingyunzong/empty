#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "test_util.h"

using namespace wbwi;
using namespace wbwi_test;



using KV = std::pair<std::string, std::string>;

std::vector<KV> DrainForward(Iterator* it) {
  std::vector<KV> out;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    out.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  return out;
}

std::vector<KV> DrainReverse(Iterator* it) {
  std::vector<KV> out;
  for (it->SeekToLast(); it->Valid(); it->Prev()) {
    out.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  return out;
}

void TestTombstoneRunForwardAndReverse() {
  SortedMapStore db;
  for (int i = 0; i < 10; ++i) {
    db.Put("key" + std::to_string(i), "v" + std::to_string(i));
  }
  WriteBatchWithIndex batch(StringAppendOperator());
  // Delete a contiguous middle run: key3..key7.
  for (int i = 3; i <= 7; ++i) {
    CHECK(batch.Delete("key" + std::to_string(i)).ok());
  }
  auto it = batch.NewIteratorWithBase(db.NewIterator());

  std::vector<KV> forward = DrainForward(it.get());
  CHECK_EQ(forward.size(), 5U);
  CHECK_EQ(forward.front().first, std::string("key0"));
  CHECK_EQ(forward.back().first, std::string("key9"));

  std::vector<KV> reverse = DrainReverse(it.get());
  CHECK_EQ(reverse.size(), 5U);
  std::reverse(reverse.begin(), reverse.end());
  CHECK(forward == reverse);

  // Seek into the deleted run must skip to the next visible key.
  it->Seek("key5");
  CHECK(it->Valid());
  CHECK_EQ(std::string(it->key()), std::string("key8"));
  it->SeekForPrev("key5");
  CHECK(it->Valid());
  CHECK_EQ(std::string(it->key()), std::string("key2"));
}

void TestAllDeletedBecomesEmpty() {
  SortedMapStore db;
  for (int i = 0; i < 6; ++i) {
    db.Put("k" + std::to_string(i), "x");
  }
  WriteBatchWithIndex batch(StringAppendOperator());
  for (int i = 0; i < 6; ++i) {
    CHECK(batch.Delete("k" + std::to_string(i)).ok());
  }
  auto it = batch.NewIteratorWithBase(db.NewIterator());
  CHECK(DrainForward(it.get()).empty());
  CHECK(DrainReverse(it.get()).empty());
  it->Seek("k0");
  CHECK(!it->Valid());
  it->SeekForPrev("k9");
  CHECK(!it->Valid());
}

void TestMergedValuesAndBatchWins() {
  SortedMapStore db;
  db.Put("a", "base-a");
  db.Put("b", "base-b");
  db.Put("c", "base-c");

  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Put("b", "batch-b").ok());       // overrides base
  CHECK(batch.Delete("c").ok());               // masks base
  CHECK(batch.Put("d", "batch-d").ok());       // brand new key
  CHECK(batch.Merge("a", "-merge").ok());      // folds onto base

  auto it = batch.NewIteratorWithBase(db.NewIterator());
  std::vector<KV> expected = {
      {"a", "base-a-merge"},
      {"b", "batch-b"},
      {"d", "batch-d"},
  };
  CHECK(DrainForward(it.get()) == expected);
  std::vector<KV> reversed = DrainReverse(it.get());
  std::reverse(reversed.begin(), reversed.end());
  CHECK(reversed == expected);
}

void TestDirectionSwitching() {
  SortedMapStore db;
  for (int i = 0; i < 8; ++i) {
    db.Put("k" + std::to_string(i), std::to_string(i));
  }
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Delete("k3").ok());
  CHECK(batch.Delete("k4").ok());
  auto it = batch.NewIteratorWithBase(db.NewIterator());

  it->SeekToFirst();
  CHECK_EQ(std::string(it->key()), std::string("k0"));
  it->Next();
  CHECK_EQ(std::string(it->key()), std::string("k1"));
  it->Next();
  CHECK_EQ(std::string(it->key()), std::string("k2"));
  it->Next();  // crosses the tombstone run forward
  CHECK_EQ(std::string(it->key()), std::string("k5"));
  it->Prev();  // switches direction and crosses the run backward
  CHECK_EQ(std::string(it->key()), std::string("k2"));
  it->Prev();
  CHECK_EQ(std::string(it->key()), std::string("k1"));
  it->Next();  // switches forward again
  CHECK_EQ(std::string(it->key()), std::string("k2"));

  // Walk all the way to the end and past it in both directions.
  it->SeekToLast();
  CHECK_EQ(std::string(it->key()), std::string("k7"));
  it->Next();
  CHECK(!it->Valid());
  it->SeekToFirst();
  CHECK_EQ(std::string(it->key()), std::string("k0"));
  it->Prev();
  CHECK(!it->Valid());
}

void TestSeekSemantics() {
  SortedMapStore db;
  db.Put("a", "1");
  db.Put("c", "3");
  db.Put("e", "5");
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Put("b", "2").ok());
  CHECK(batch.Delete("c").ok());
  CHECK(batch.Put("f", "6").ok());
  auto it = batch.NewIteratorWithBase(db.NewIterator());

  it->Seek("c");  // c deleted: next visible is e
  CHECK(it->Valid());
  CHECK_EQ(std::string(it->key()), std::string("e"));
  it->Seek("z");
  CHECK(!it->Valid());
  it->SeekForPrev("c");  // prev visible before/at c is b
  CHECK(it->Valid());
  CHECK_EQ(std::string(it->key()), std::string("b"));
  it->SeekForPrev("0");
  CHECK(!it->Valid());
  it->SeekForPrev("f");
  CHECK(it->Valid());
  CHECK_EQ(std::string(it->key()), std::string("f"));
}

void TestBatchOnlyIterator() {
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Put("a", "1").ok());
  CHECK(batch.Delete("b").ok());
  CHECK(batch.Merge("c", "x").ok());
  auto it = batch.NewIterator();
  std::vector<KV> forward = DrainForward(it.get());
  CHECK_EQ(forward.size(), 3U);
  CHECK_EQ(forward[0].first, std::string("a"));
  CHECK_EQ(forward[1].first, std::string("b"));
  CHECK_EQ(forward[1].second, std::string());  // tombstone -> empty value
  CHECK_EQ(forward[2].first, std::string("c"));

  std::vector<KV> reverse = DrainReverse(it.get());
  std::reverse(reverse.begin(), reverse.end());
  CHECK(reverse == forward);
}



std::vector<std::pair<std::string, TestFn>> IteratorTests() {
  return {
      {"TombstoneRunForwardAndReverse", TestTombstoneRunForwardAndReverse},
      {"AllDeletedBecomesEmpty", TestAllDeletedBecomesEmpty},
      {"MergedValuesAndBatchWins", TestMergedValuesAndBatchWins},
      {"DirectionSwitching", TestDirectionSwitching},
      {"SeekSemantics", TestSeekSemantics},
      {"BatchOnlyIterator", TestBatchOnlyIterator},
  };
}
