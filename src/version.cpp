#include "gsb/cp/version.hpp"

#include <cstddef>

namespace gsb::cp {

namespace {

bool isAllDigits(const std::string& value) {
    if (value.empty()) {
        return false;
    }
    for (char ch : value) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    return true;
}

// Compare canonical decimal counters without integer overflow: strip leading
// zeros, then compare digit count and lexicographic digits.
int compareDecimal(const std::string& a, const std::string& b) {
    std::size_t start_a = 0;
    while (start_a + 1 < a.size() && a[start_a] == '0') {
        ++start_a;
    }
    std::size_t start_b = 0;
    while (start_b + 1 < b.size() && b[start_b] == '0') {
        ++start_b;
    }
    const std::size_t length_a = a.size() - start_a;
    const std::size_t length_b = b.size() - start_b;
    if (length_a != length_b) {
        return length_a < length_b ? -1 : 1;
    }
    for (std::size_t i = 0; i < length_a; ++i) {
        const char ca = a[start_a + i];
        const char cb = b[start_b + i];
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
    }
    return 0;
}

} // namespace

int compareResourceVersion(const std::string& a, const std::string& b) {
    if (isAllDigits(a) && isAllDigits(b)) {
        return compareDecimal(a, b);
    }
    if (a == b) {
        return 0;
    }
    return a < b ? -1 : 1;
}

bool resourceVersionNewer(const std::string& candidate, const std::string& current) {
    return compareResourceVersion(candidate, current) > 0;
}

} // namespace gsb::cp
