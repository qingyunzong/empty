#include "test_framework.hpp"

void run_pda_tests();
void run_mask_tests();
void run_rollback_tests();
void run_e2e_tests();

int main() {
  run_pda_tests();
  run_mask_tests();
  run_rollback_tests();
  run_e2e_tests();
  return cdtest::summary();
}
