#include "test_util.hpp"

int main() {
  return ::mini_blobdb::test::TestRegistry::Instance().RunAll();
}
