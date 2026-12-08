#pragma once

#include "sb_test_util.hpp"

#include <filesystem>
#include <string>
#include <unistd.h>

namespace sb_test {

inline std::filesystem::path unique_test_dir(const std::string& prefix) {
    std::filesystem::path directory =
        std::filesystem::current_path() /
        (prefix + "_" + std::to_string(static_cast<long long>(::getpid())));

    std::error_code error;
    std::filesystem::remove_all(directory, error);
    std::filesystem::create_directories(directory, error);
    SB_CHECK(!error);
    return directory;
}

} // namespace sb_test
