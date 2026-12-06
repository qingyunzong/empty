#include "mc_test.hpp"

int main(int argc, char** argv) {
    const char* filter = (argc > 1) ? argv[1] : nullptr;
    return mctest::runAll(filter);
}
