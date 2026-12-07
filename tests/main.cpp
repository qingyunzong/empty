#include "test_harness.hpp"

#include <cstdlib>
#include <iostream>
#include <typeinfo>

int main() {
    int failed_cases = 0;
    const auto& cases = gsb::test::registry();

    for (const gsb::test::TestCase& test_case : cases) {
        std::cout << "[ RUN  ] " << test_case.name << '\n';
        try {
            test_case.fn();
            std::cout << "[ PASS ] " << test_case.name << '\n';
        } catch (const gsb::test::CheckFailure& ex) {
            ++failed_cases;
            std::cout << "[ FAIL ] " << test_case.name << " -- " << ex.what() << '\n';
        } catch (const std::exception& ex) {
            ++failed_cases;
            std::cout << "[ FAIL ] " << test_case.name << " -- uncaught "
                      << typeid(ex).name() << ": " << ex.what() << '\n';
        }
    }

    const gsb::test::Counters& counters = gsb::test::counters();
    std::cout << "\n============================================================\n";
    std::cout << cases.size() << " test cases, " << counters.checks << " assertions, "
              << counters.failures << " failed assertions, " << failed_cases
              << " failed cases\n";
    std::cout << "============================================================\n";
    return failed_cases == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
