// Performance and zero-copy verification for pe_safe.
// Builds a 64 MiB image (large section raw data) and times repeated parses.

#include "pe_safe/pe_safe.hpp"
#include "pe_builder.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    constexpr std::size_t kTargetSize = 64ull * 1024 * 1024;
    int kIterations = argc >= 2 ? std::atoi(argv[1]) : 100;

    pe_test::Bytes image = pe_test::build_pe(pe_test::Options{});

    // Inflate the first section's raw payload to reach 64 MiB, then patch
    // SizeOfRawData and the certificate location (which is file-offset based
    // and must move to the new end of file).
    std::size_t coff = 0x44;
    std::size_t opt_h = coff + 20;
    std::size_t dir = opt_h + 96;
    std::size_t sect = dir + 128;

    std::uint32_t headers_file = pe_test::get32(image, opt_h + 60);
    std::uint32_t old_raw_size = pe_test::get32(image, sect + 16);
    std::uint32_t old_cert_offset = pe_test::get32(image, dir + 4 * 8);
    std::uint32_t cert_length = pe_test::get32(image, dir + 4 * 8 + 4);

    // Extract certificate bytes before resizing.
    pe_test::Bytes cert(image.begin() + old_cert_offset,
                        image.begin() + old_cert_offset + cert_length);
    image.resize(headers_file + old_raw_size); // strip certificate first

    std::uint32_t new_raw_size =
        static_cast<std::uint32_t>(kTargetSize - headers_file);
    image.resize(headers_file + new_raw_size, 0);

    pe_test::put32(image, sect + 16, new_raw_size);

    // Re-append the certificate at the new 8-byte aligned EOF.
    if (image.size() % 8 != 0) image.resize((image.size() + 7) & ~7u, 0);
    std::uint32_t new_cert_offset =
        static_cast<std::uint32_t>(image.size());
    image.insert(image.end(), cert.begin(), cert.end());
    pe_test::put32(image, dir + 4 * 8, new_cert_offset);

    std::printf("image size: %zu bytes (%.1f MiB)\n", image.size(),
                image.size() / (1024.0 * 1024.0));

    std::unique_ptr<pe_safe::PeImage> parsed;
    pe_safe::ParseError error =
        pe_safe::parse(image.data(), image.size(), parsed);
    if (error != pe_safe::ParseError::kOk) {
        std::printf("initial parse failed: %s\n", pe_safe::to_string(error));
        return 1;
    }

    // Zero-copy proof: every returned view must alias the source buffer.
    bool zero_copy = true;
    const std::uint8_t* base = image.data();
    for (const auto& dll : parsed->imports()) {
        auto inside = [&](std::string_view sv) {
            return reinterpret_cast<const std::uint8_t*>(sv.data()) >= base &&
                   reinterpret_cast<const std::uint8_t*>(sv.data()) <
                       base + image.size();
        };
        zero_copy &= inside(dll.name);
        for (const auto& fn : dll.functions)
            if (!fn.name.empty()) zero_copy &= inside(fn.name);
    }
    for (const auto& part : parsed->authenticode().hash_parts) {
        zero_copy &= reinterpret_cast<const std::uint8_t*>(part.data()) >=
                         base;
    }
    std::printf("zero-copy views: %s\n", zero_copy ? "yes" : "NO");

    double worst_ms = 0;
    double total_ms = 0;
    for (int i = 0; i < kIterations; ++i) {
        std::unique_ptr<pe_safe::PeImage> scratch;
        auto t0 = std::chrono::steady_clock::now();
        pe_safe::ParseError e =
            pe_safe::parse(image.data(), image.size(), scratch);
        auto t1 = std::chrono::steady_clock::now();
        if (e != pe_safe::ParseError::kOk) {
            std::printf("iter %d failed: %s\n", i, pe_safe::to_string(e));
            return 1;
        }
        double ms =
            std::chrono::duration<double, std::milli>(t1 - t0).count();
        worst_ms = std::max(worst_ms, ms);
        total_ms += ms;
    }
    std::printf("parses: %d  avg: %.3f ms  worst: %.3f ms  budget: 20 ms\n",
                kIterations, total_ms / kIterations, worst_ms);
    std::printf("PERF: %s\n", worst_ms < 20.0 ? "PASS" : "FAIL");
    return (worst_ms < 20.0 && zero_copy) ? 0 : 1;
}
