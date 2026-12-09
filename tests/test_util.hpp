#pragma once

#include <cstdio>
#include <cinttypes>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <unistd.h>

namespace mktest {

inline std::filesystem::path make_temp_directory(const std::string& prefix) {
    const char* temporary = std::getenv("TMPDIR");
    std::filesystem::path base = (temporary != nullptr && temporary[0] != '\0')
                                     ? std::filesystem::path(temporary)
                                     : std::filesystem::path(".");
    std::error_code error;
    std::filesystem::create_directories(base, error);
    if (error) throw std::runtime_error("cannot create TMPDIR: " + error.message());

    const std::string pattern = (base / (prefix + "-XXXXXX")).string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    if (::mkdtemp(buffer.data()) == nullptr) {
        throw std::runtime_error("mkdtemp failed for " + pattern);
    }
    return std::filesystem::path(buffer.data());
}

inline void remove_directory(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::remove_all(path, error);
}

struct TempDirectory {
    explicit TempDirectory(std::string prefix = "mk-test") : path(make_temp_directory(prefix)) {}
    ~TempDirectory() { remove_directory(path); }
    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    std::filesystem::path path;
};

inline std::string data_file_name(std::uint64_t id) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "data-%06llu.sst",
                  static_cast<unsigned long long>(id));
    return buffer;
}

inline void write_bytes_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("cannot write " + path.string());
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!output) throw std::runtime_error("write failed " + path.string());
}

}  // namespace mktest
