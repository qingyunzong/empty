#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "mdverify/mdverify.hpp"

namespace {

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(stream),
        std::istreambuf_iterator<char>());
}

void print_issues(const std::vector<mdv::Issue>& issues) {
    for (const mdv::Issue& issue : issues) {
        std::printf("  [%s] %s: %s\n",
                    mdv::to_string(issue.severity).data(),
                    mdv::to_string(issue.code).data(),
                    issue.message.c_str());
    }
}

int inspect_superblock(const std::vector<std::uint8_t>& bytes) {
    auto result = mdv::parse_superblock_1(bytes);
    if (!result.ok()) {
        std::printf("superblock rejected: %s (%s)\n",
                    mdv::to_string(result.error().code).data(),
                    result.error().message.c_str());
        return 1;
    }
    const mdv::Superblock1& sb = result.value();
    std::printf(
        "MD v1.%u superblock: level=%d raid_disks=%u events=%llu size=%llu\n",
        sb.major_version, sb.level, sb.raid_disks,
        static_cast<unsigned long long>(sb.events),
        static_cast<unsigned long long>(sb.size));
    std::printf("checksum: checked=%d verified=%d (computed=0x%08x "
                "stored=0x%08x, covered=%zu bytes)\n",
                sb.checksum_checked, sb.checksum_verified,
                sb.computed_csum, sb.sb_csum, sb.checksum_covered_bytes);
    print_issues(sb.issues);

    auto bblog = mdv::parse_bad_block_log(bytes, sb);
    if (bblog.ok() && bblog.value().present) {
        std::printf("bad block log: %zu range(s)\n",
                    bblog.value().ranges.size());
        for (const mdv::BadBlockRange& range : bblog.value().ranges) {
            std::printf("  [%llu, %llu)\n",
                        static_cast<unsigned long long>(range.start_sector),
                        static_cast<unsigned long long>(range.end_sector));
        }
        print_issues(bblog.value().issues);
    }
    return sb.checksum_verified ? 0 : 2;
}

int inspect_bitmap(const std::vector<std::uint8_t>& bytes) {
    auto result = mdv::parse_bitmap(bytes);
    if (!result.ok()) {
        std::printf("bitmap rejected: %s (%s)\n",
                    mdv::to_string(result.error().code).data(),
                    result.error().message.c_str());
        return 1;
    }
    const mdv::BitmapInfo& bm = result.value();
    std::printf("write-intent bitmap v%u: chunks=%zu set=%zu chunksize=%u\n",
                bm.version >> 28, bm.total_bits, bm.set_bits,
                bm.chunksize_bytes);
    print_issues(bm.issues);
    return bm.issues.empty() ? 0 : 2;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr,
                     "usage: %s <sb|bitmap> <file>\n"
                     "  sb     : inspect an MD v1.x superblock image\n"
                     "  bitmap : inspect a write-intent bitmap image\n",
                     argv[0]);
        return 64;
    }
    const std::string mode = argv[1];
    const std::vector<std::uint8_t> bytes = read_file(argv[2]);
    if (bytes.empty()) {
        std::fprintf(stderr, "cannot read %s\n", argv[2]);
        return 66;
    }
    if (mode == "sb") return inspect_superblock(bytes);
    if (mode == "bitmap") return inspect_bitmap(bytes);
    std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
    return 64;
}
