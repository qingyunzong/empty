#include <string>
#include <vector>

#include "test_util.h"

using namespace wbwi;
using namespace wbwi_test;



void TestPutMergeInterleaving() {
  WriteBatchWithIndex batch(UInt64AddOperator());
  SortedMapStore db;
  db.Put("ctr", "100");

  CHECK(batch.Merge("ctr", "1").ok());
  CHECK(batch.Merge("ctr", "2").ok());
  std::string value;
  CHECK(batch.GetFromBatchAndDB(db, "ctr", &value).ok());
  CHECK_EQ(value, std::string("103"));

  CHECK(batch.Put("ctr", "50").ok());
  CHECK(batch.Merge("ctr", "5").ok());
  CHECK(batch.GetFromBatchAndDB(db, "ctr", &value).ok());
  CHECK_EQ(value, std::string("55"));

  CHECK(batch.Delete("ctr").ok());
  CHECK(batch.GetFromBatchAndDB(db, "ctr", &value).IsNotFound());
  CHECK_EQ(batch.GetFromBatch("ctr", nullptr),
           WriteBatchWithIndex::ReadResult::kTombstone);

  // A merge after a delete folds onto the empty base left by the tombstone.
  CHECK(batch.Merge("ctr", "9").ok());
  CHECK(batch.GetFromBatchAndDB(db, "ctr", &value).ok());
  CHECK_EQ(value, std::string("9"));
}

void TestStringAppendChain() {
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Merge("list", "a").ok());
  CHECK(batch.Merge("list", "b").ok());
  CHECK(batch.Put("list", "z").ok());
  CHECK(batch.Merge("list", "1").ok());
  CHECK(batch.Merge("list", "2").ok());

  std::string value;
  CHECK_EQ(batch.GetFromBatch("list", &value),
           WriteBatchWithIndex::ReadResult::kValue);
  CHECK_EQ(value, std::string("z12"));
}

void TestOverwriteKeyMode() {
  WriteBatchWithIndex batch(StringAppendOperator(), /*overwrite_key=*/true);
  CHECK(batch.Put("k", "v1").ok());
  CHECK(batch.Put("k", "v2").ok());
  CHECK(batch.Merge("k", "m").ok());
  std::string value;
  CHECK_EQ(batch.GetFromBatch("k", &value),
           WriteBatchWithIndex::ReadResult::kValue);
  CHECK_EQ(value, std::string("v2m"));
  CHECK_EQ(batch.Count(), 3U);

  WriteBatchWithIndex overwrite_batch(StringAppendOperator(), true);
  CHECK(overwrite_batch.Put("a", "1").ok());
  CHECK(overwrite_batch.Delete("a").ok());
  CHECK(overwrite_batch.Merge("a", "x").ok());
  CHECK_EQ(overwrite_batch.GetFromBatch("a", nullptr),
           WriteBatchWithIndex::ReadResult::kMergeOnly);
}

void TestSingleDeleteMasksBase() {
  WriteBatchWithIndex batch(StringAppendOperator());
  SortedMapStore db;
  db.Put("a", "base");
  CHECK(batch.SingleDelete("a").ok());
  std::string value;
  CHECK(batch.GetFromBatchAndDB(db, "a", &value).IsNotFound());
}

void TestMergeWithoutOperator() {
  WriteBatchWithIndex batch;
  CHECK(batch.Merge("k", "v").ok());
  std::string value;
  CHECK(batch.GetFromBatch("k", &value) ==
        WriteBatchWithIndex::ReadResult::kMergeOnly);
  SortedMapStore db;
  db.Put("k", "base");
  CHECK(batch.GetFromBatchAndDB(db, "k", &value).IsInvalidArgument());
}

void TestCorruptMergeOperand() {
  WriteBatchWithIndex batch(UInt64AddOperator());
  SortedMapStore db;
  db.Put("ctr", "10");
  CHECK(batch.Merge("ctr", "not-a-number").ok());
  std::string value;
  CHECK(batch.GetFromBatchAndDB(db, "ctr", &value).IsCorruption());
}

void TestPointLookupBaselinePassthrough() {
  WriteBatchWithIndex batch(StringAppendOperator());
  SortedMapStore db;
  db.Put("base-only", "x");
  std::string value;
  CHECK(batch.GetFromBatchAndDB(db, "base-only", &value).ok());
  CHECK_EQ(value, std::string("x"));
  CHECK(batch.GetFromBatchAndDB(db, "missing", &value).IsNotFound());
}



std::vector<std::pair<std::string, TestFn>> MergeTests() {
  return {
      {"PutMergeInterleaving", TestPutMergeInterleaving},
      {"StringAppendChain", TestStringAppendChain},
      {"OverwriteKeyMode", TestOverwriteKeyMode},
      {"SingleDeleteMasksBase", TestSingleDeleteMasksBase},
      {"MergeWithoutOperator", TestMergeWithoutOperator},
      {"CorruptMergeOperand", TestCorruptMergeOperand},
      {"PointLookupBaselinePassthrough", TestPointLookupBaselinePassthrough},
  };
}
