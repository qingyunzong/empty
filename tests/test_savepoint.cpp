#include <string>
#include <vector>

#include "test_util.h"

using namespace wbwi;
using namespace wbwi_test;



void TestBasicSavePointRollback() {
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Put("a", "1").ok());
  batch.SetSavePoint();
  CHECK(batch.Put("a", "2").ok());
  CHECK(batch.Put("b", "3").ok());
  CHECK_EQ(batch.Count(), 3U);

  CHECK(batch.RollbackToSavePoint().ok());
  CHECK_EQ(batch.Count(), 1U);
  std::string value;
  CHECK_EQ(batch.GetFromBatch("a", &value),
           WriteBatchWithIndex::ReadResult::kValue);
  CHECK_EQ(value, std::string("1"));
  CHECK_EQ(batch.GetFromBatch("b", nullptr),
           WriteBatchWithIndex::ReadResult::kNotFound);
  CHECK(!batch.HasSavePoint());
  CHECK(batch.RollbackToSavePoint().IsInvalidArgument());
  CHECK(batch.PopSavePoint().IsInvalidArgument());
}

void TestNestedSavePointsSameKey() {
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Put("k", "v0").ok());
  batch.SetSavePoint();  // outer
  CHECK(batch.Put("k", "v1").ok());
  CHECK(batch.Merge("k", "m1").ok());
  batch.SetSavePoint();  // inner
  CHECK(batch.Delete("k").ok());
  CHECK(batch.Put("new", "x").ok());

  CHECK_EQ(batch.GetFromBatch("k", nullptr),
           WriteBatchWithIndex::ReadResult::kTombstone);
  CHECK(batch.RollbackToSavePoint().ok());  // undo inner

  std::string value;
  CHECK_EQ(batch.GetFromBatch("k", &value),
           WriteBatchWithIndex::ReadResult::kValue);
  CHECK_EQ(value, std::string("v1m1"));
  CHECK_EQ(batch.GetFromBatch("new", nullptr),
           WriteBatchWithIndex::ReadResult::kNotFound);

  CHECK(batch.RollbackToSavePoint().ok());  // undo outer
  CHECK_EQ(batch.GetFromBatch("k", &value),
           WriteBatchWithIndex::ReadResult::kValue);
  CHECK_EQ(value, std::string("v0"));
  CHECK_EQ(batch.Count(), 1U);
}

void TestPopSavePoint() {
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Put("k", "v0").ok());
  batch.SetSavePoint();  // outer
  CHECK(batch.Put("k", "v1").ok());
  batch.SetSavePoint();  // inner
  CHECK(batch.Put("k", "v2").ok());
  CHECK(batch.PopSavePoint().ok());  // drop inner
  CHECK(batch.HasSavePoint());
  CHECK(batch.RollbackToSavePoint().ok());  // roll back to outer

  std::string value;
  CHECK_EQ(batch.GetFromBatch("k", &value),
           WriteBatchWithIndex::ReadResult::kValue);
  CHECK_EQ(value, std::string("v0"));
}

void TestMergeChainRollback() {
  WriteBatchWithIndex batch(UInt64AddOperator());
  CHECK(batch.Merge("ctr", "5").ok());
  CHECK(batch.Merge("ctr", "7").ok());
  batch.SetSavePoint();
  CHECK(batch.Merge("ctr", "10").ok());
  CHECK(batch.Delete("ctr").ok());

  CHECK(batch.RollbackToSavePoint().ok());
  SortedMapStore db;
  db.Put("ctr", "100");
  std::string value;
  CHECK(batch.GetFromBatchAndDB(db, "ctr", &value).ok());
  CHECK_EQ(value, std::string("112"));

  // Merge-only key absent in the baseline folds from zero.
  std::string only;
  CHECK(batch.GetFromBatchAndDB(db, "ghost", &only).IsNotFound());
  CHECK(batch.Merge("ghost", "3").ok());
  CHECK(batch.Merge("ghost", "4").ok());
  CHECK(batch.GetFromBatchAndDB(db, "ghost", &only).ok());
  CHECK_EQ(only, std::string("7"));
}

void TestDeleteThenPutInsideSavePoint() {
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Put("k", "keep").ok());
  batch.SetSavePoint();
  CHECK(batch.Delete("k").ok());
  CHECK(batch.Put("other", "o").ok());
  CHECK(batch.RollbackToSavePoint().ok());

  // No ghost keys: the index must look exactly as before the save point.
  auto it = batch.NewIterator();
  it->SeekToFirst();
  CHECK(it->Valid());
  CHECK_EQ(std::string(it->key()), std::string("k"));
  it->Next();
  CHECK(!it->Valid());
}

void TestOverwriteKeySavePoint() {
  WriteBatchWithIndex batch(UInt64AddOperator(), /*overwrite_key=*/true);
  CHECK(batch.Put("k", "1").ok());
  batch.SetSavePoint();
  CHECK(batch.Merge("k", "2").ok());
  CHECK(batch.Delete("k").ok());
  CHECK_EQ(batch.GetFromBatch("k", nullptr),
           WriteBatchWithIndex::ReadResult::kTombstone);
  CHECK(batch.RollbackToSavePoint().ok());

  std::string value;
  CHECK_EQ(batch.GetFromBatch("k", &value),
           WriteBatchWithIndex::ReadResult::kValue);
  CHECK_EQ(value, std::string("1"));
}

void TestClear() {
  WriteBatchWithIndex batch(StringAppendOperator());
  CHECK(batch.Put("a", "1").ok());
  batch.SetSavePoint();
  CHECK(batch.Put("b", "2").ok());
  batch.Clear();
  CHECK(!batch.HasSavePoint());
  CHECK_EQ(batch.Count(), 0U);
  CHECK_EQ(batch.GetFromBatch("a", nullptr),
           WriteBatchWithIndex::ReadResult::kNotFound);
  CHECK(batch.DataSize() >= 12U);
  CHECK(batch.Put("a", "fresh").ok());
}



std::vector<std::pair<std::string, TestFn>> SavePointTests() {
  return {
      {"BasicSavePointRollback", TestBasicSavePointRollback},
      {"NestedSavePointsSameKey", TestNestedSavePointsSameKey},
      {"PopSavePoint", TestPopSavePoint},
      {"MergeChainRollback", TestMergeChainRollback},
      {"DeleteThenPutInsideSavePoint", TestDeleteThenPutInsideSavePoint},
      {"OverwriteKeySavePoint", TestOverwriteKeySavePoint},
      {"Clear", TestClear},
  };
}
