#include <vector>
#include <string>

#include "test_util.h"

using namespace wbwi_test;

std::vector<std::pair<std::string, TestFn>> SavePointTests();
std::vector<std::pair<std::string, TestFn>> MergeTests();
std::vector<std::pair<std::string, TestFn>> IteratorTests();
std::vector<std::pair<std::string, TestFn>> FuzzTests();

int main() {
  std::vector<std::pair<std::string, TestFn>> all;
  for (auto tests : {SavePointTests(), MergeTests(), IteratorTests(),
                     FuzzTests()}) {
    for (auto& test : tests) {
      all.push_back(std::move(test));
    }
  }
  return RunAllTests(all);
}
