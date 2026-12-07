#include "test_framework.hpp"

#include <exception>

namespace alerteng::test {

std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

Registrar::Registrar(std::string suite, std::string name, std::function<void()> fn) {
    registry().push_back(TestCase{std::move(suite), std::move(name), std::move(fn)});
}

void fail(const std::string& message) {
    throw AssertionError{message};
}

}  // namespace alerteng::test

int main() {
    int failed = 0;
    for (const auto& test : alerteng::test::registry()) {
        try {
            test.fn();
            std::cout << "[ PASS ] " << test.suite << "." << test.name << '\n';
        } catch (const alerteng::test::AssertionError& error) {
            ++failed;
            std::cout << "[ FAIL ] " << test.suite << "." << test.name << ": "
                      << error.message << '\n';
        } catch (const std::exception& error) {
            ++failed;
            std::cout << "[ FAIL ] " << test.suite << "." << test.name
                      << ": exception: " << error.what() << '\n';
        }
    }
    std::cout << alerteng::test::registry().size() - failed << '/'
              << alerteng::test::registry().size() << " tests passed\n";
    return failed == 0 ? 0 : 1;
}
