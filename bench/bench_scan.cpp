#include "fixture.hpp"

#include "sqlite_recovery/sqlite_recovery.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::filesystem::path make_temp_path() {
    const auto directory = std::filesystem::temp_directory_path();
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return directory / ("sqlite3_recovery_bench_" + std::to_string(stamp) + ".db");
}

bool write_database(const std::filesystem::path& path, std::uint32_t size_mib) {
    constexpr std::uint32_t page_size = 4096u;
    const std::uint64_t total_bytes = static_cast<std::uint64_t>(size_mib) * 1024u * 1024u;
    if (total_bytes % page_size != 0u) {
        return false;
    }
    const std::uint32_t page_count = static_cast<std::uint32_t>(total_bytes / page_size);

    std::vector<std::uint8_t> page(page_size, 0u);
    const char magic[16] = {'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f',
                            'o', 'r', 'm', 'a', 't', ' ', '3', '\0'};
    std::copy_n(magic, 16, page.data());
    fixture::put_be16(page, 16u, page_size);
    page[18] = 1u;
    page[19] = 1u;
    page[21] = 64u;
    page[22] = 32u;
    page[23] = 32u;
    fixture::put_be32(page, 28u, page_count);
    fixture::put_be32(page, 44u, 4u);
    fixture::put_be32(page, 56u, 1u);
    fixture::put_be32(page, 96u, 3040000u);
    page[100] = 10u; // empty table leaf, header starts after the database header
    fixture::put_be16(page, 103u, 0u);
    fixture::put_be16(page, 105u, page_size);

    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        return false;
    }
    bool ok = std::fwrite(page.data(), 1u, page.size(), file) == page.size();
    std::fill(page.begin(), page.end(), 0u);
    page[0] = 10u;
    fixture::put_be16(page, 3u, 0u);
    fixture::put_be16(page, 5u, page_size);

    for (std::uint32_t i = 1u; ok && i < page_count; ++i) {
        ok = std::fwrite(page.data(), 1u, page.size(), file) == page.size();
    }
    std::fclose(file);
    return ok;
}

template <typename Fn>
double elapsed_ms(Fn&& function) {
    const auto begin = std::chrono::steady_clock::now();
    function();
    const auto end = std::chrono::steady_clock::now();
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

} // namespace

int main(int argc, char** argv) {
    std::uint32_t size_mib = 100u;
    double require_ms = 0.0;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument == "--size-mib" && i + 1 < argc) {
            size_mib = static_cast<std::uint32_t>(std::stoul(argv[++i]));
        } else if (argument == "--require-ms" && i + 1 < argc) {
            require_ms = std::stod(argv[++i]);
        }
    }

    const auto path = make_temp_path();
    if (!write_database(path, size_mib)) {
        std::cerr << "failed to generate benchmark database at " << path << '\n';
        return 1;
    }

    auto db = sqlite_recovery::Database::open(path);
    if (!db.ok()) {
        std::cerr << db.diagnostic().to_string() << '\n';
        std::filesystem::remove(path);
        return 1;
    }

    const double raw_ms = elapsed_ms([&] { (void)db.value().scan_pages(); });
    const double parsed_ms = elapsed_ms([&] {
        for (std::uint32_t page = 1u; page <= db.value().page_count(); ++page) {
            (void)db.value().btree_page(page);
        }
    });

    const double bytes = static_cast<double>(db.value().file_size());
    std::cout << "size=" << bytes / (1024.0 * 1024.0) << " MiB"
              << " pages=" << db.value().page_count()
              << " raw_scan_ms=" << raw_ms
              << " parsed_scan_ms=" << parsed_ms
              << " peak_cache_bytes=" << db.value().peak_cache_bytes() << '\n';

    const bool cache_ok =
        db.value().peak_cache_bytes() <= sqlite_recovery::kMaxCacheBytes;
    if (!cache_ok) {
        std::cerr << "cache budget exceeded: " << db.value().peak_cache_bytes() << '\n';
    }

#if defined(__SANITIZE_ADDRESS__)
    const bool enforce_time = false;
#else
    const bool enforce_time = require_ms > 0.0;
#endif
    const bool time_ok = !enforce_time || parsed_ms < require_ms;
    if (!time_ok) {
        std::cerr << "parsed full-page scan exceeded " << require_ms << " ms\n";
    }

    std::filesystem::remove(path);
    return cache_ok && time_ok ? 0 : 1;
}
