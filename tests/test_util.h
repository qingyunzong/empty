#ifndef WBWI_TESTS_TEST_UTIL_H
#define WBWI_TESTS_TEST_UTIL_H

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "wbwi/write_batch_with_index.h"

namespace wbwi_test {

struct TestState {
  int checks = 0;
  int failures = 0;
};

inline TestState& State() {
  static TestState state;
  return state;
}

#define CHECK(cond)                                                      \
  do {                                                                   \
    ++::wbwi_test::State().checks;                                       \
    if (!(cond)) {                                                       \
      ++::wbwi_test::State().failures;                                   \
      std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #cond,         \
                   __FILE__, __LINE__);                                  \
    }                                                                    \
  } while (0)

#define CHECK_EQ(a, b)                                                   \
  do {                                                                   \
    ++::wbwi_test::State().checks;                                       \
    auto _va = (a);                                                      \
    auto _vb = (b);                                                      \
    if (!(_va == _vb)) {                                                 \
      ++::wbwi_test::State().failures;                                   \
      std::fprintf(stderr, "CHECK_EQ failed: %s == %s (%s:%d)\n", #a,   \
                   #b, __FILE__, __LINE__);                              \
    }                                                                    \
  } while (0)

// Ordered in-memory baseline snapshot implementing the library interfaces.
class SortedMapStore final : public wbwi::KeyValueStore {
 public:
  using Map = std::map<std::string, std::string, std::less<>>;

  void Put(std::string key, std::string value) {
    data_[std::move(key)] = std::move(value);
  }
  void Delete(std::string key) { data_.erase(key); }
  const Map& data() const { return data_; }

  wbwi::Status Get(std::string_view key, std::string* value) const override {
    auto it = data_.find(key);
    if (it == data_.end()) {
      return wbwi::Status::NotFound();
    }
    if (value != nullptr) {
      *value = it->second;
    }
    return wbwi::Status::OK();
  }

  std::unique_ptr<wbwi::Iterator> NewIterator() const override;

 private:
  Map data_;
};

class SortedMapIterator final : public wbwi::Iterator {
 public:
  explicit SortedMapIterator(const SortedMapStore::Map* data)
      : data_(data), it_(data_->end()) {}

  bool Valid() const override { return it_ != data_->end(); }
  void Seek(std::string_view target) override { it_ = data_->lower_bound(target); }
  void SeekForPrev(std::string_view target) override {
    auto found = data_->upper_bound(target);
    it_ = (found == data_->begin()) ? data_->end() : std::prev(found);
  }
  void SeekToFirst() override { it_ = data_->begin(); }
  void SeekToLast() override {
    it_ = data_->empty() ? data_->end() : std::prev(data_->end());
  }
  void Next() override {
    if (Valid()) {
      ++it_;
    }
  }
  void Prev() override {
    if (Valid()) {
      it_ = (it_ == data_->begin()) ? data_->end() : std::prev(it_);
    }
  }
  std::string_view key() const override { return it_->first; }
  std::string_view value() const override { return it_->second; }

 private:
  const SortedMapStore::Map* data_;
  SortedMapStore::Map::const_iterator it_;
};

inline std::unique_ptr<wbwi::Iterator> SortedMapStore::NewIterator() const {
  return std::make_unique<SortedMapIterator>(&data_);
}

using TestFn = std::function<void()>;

inline int RunAllTests(const std::vector<std::pair<std::string, TestFn>>& tests) {
  for (const auto& test : tests) {
    int before = State().failures;
    test.second();
    if (State().failures == before) {
      std::printf("[ PASS ] %s\n", test.first.c_str());
    } else {
      std::printf("[ FAIL ] %s\n", test.first.c_str());
    }
  }
  std::printf("checks=%d failures=%d\n", State().checks, State().failures);
  return State().failures == 0 ? 0 : 1;
}

}  // namespace wbwi_test

#endif  // WBWI_TESTS_TEST_UTIL_H
