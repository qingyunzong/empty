// SPDX-License-Identifier: MIT
#include "test_framework.hpp"

#include <cstdio>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    std::string filter;
    if (argc > 1) {
        filter = argv[1];
    }

    std::size_t ran = 0;
    std::size_t failed = 0;

    for (const skmap_test::TestCase& test : skmap_test::test_registry()) {
        if (!filter.empty() && std::strstr(test.name.c_str(), filter.c_str()) == nullptr) {
            continue;
        }
        ++ran;
        try {
            test.function();
            std::printf("[PASS] %s\n", test.name.c_str());
        } catch (const std::exception& error) {
            ++failed;
            std::printf("[FAIL] %s\n       %s\n", test.name.c_str(), error.what());
        } catch (...) {
            ++failed;
            std::printf("[FAIL] %s\n       unknown exception\n", test.name.c_str());
        }
    }

    std::printf("\n%zu test(s) ran, %zu failed\n", ran, failed);
    return failed == 0 ? 0 : 1;
}
