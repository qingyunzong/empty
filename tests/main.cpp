#include "test_framework.hpp"
#include "test_suites.hpp"

namespace dmi_test {

int g_checks = 0;
int g_failures = 0;

void report_failure(const char* file, int line, const std::string& message) {
    ++g_failures;
    std::fprintf(stderr, "%s:%d: %s\n", file, line, message.c_str());
}

}  // namespace dmi_test

int main() {
    std::printf("dm_integrity test suite\n");

    dmi_test::run_crypto_suite();
    dmi_test::run_layout_suite();
    dmi_test::run_journal_suite();
    dmi_test::run_integrity_suite();

    std::printf("\n==== %d checks, %d failures ====\n", dmi_test::g_checks,
                dmi_test::g_failures);
    return dmi_test::g_failures == 0 ? 0 : 1;
}
