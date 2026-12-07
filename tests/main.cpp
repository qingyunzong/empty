#include "test_framework.hpp"

void run_map_cache_tests();
void run_rloc_selector_tests();
void run_lisp_header_tests();
void run_map_version_tests();
void run_integration_tests();

int main() {
    std::printf("=== LISP control library test suite (C++17) ===\n");

    run_map_cache_tests();
    run_rloc_selector_tests();
    run_lisp_header_tests();
    run_map_version_tests();
    run_integration_tests();

    std::printf("=== checks: %d, failures: %d ===\n", lisp_test::check_count(),
                lisp_test::failure_count());
    return lisp_test::failure_count() == 0 ? 0 : 1;
}
