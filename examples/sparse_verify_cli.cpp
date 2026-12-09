#include "sparse_verify/sparse_verify.hpp"

#include <cstdio>
#include <cstring>
#include <exception>

int main(int argc, char** argv) {
    if (argc < 2 || std::strcmp(argv[1], "--help") == 0) {
        std::printf("usage: %s <sparse-image> [--crc] [--allow-trailing]\n",
                    argc > 0 ? argv[0] : "sparse_verify_cli");
        return argc == 1 ? 2 : 0;
    }

    sparse_verify::VerifyOptions options;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--crc") == 0) {
            options.verify_crc = true;
        } else if (std::strcmp(argv[i], "--allow-trailing") == 0) {
            options.reject_trailing_bytes = false;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", argv[i]);
            return 2;
        }
    }

    try {
        sparse_verify::FileReader reader(argv[1]);
        const sparse_verify::VerifyResult result =
            sparse_verify::verify(reader, options);

        std::printf("image: %s\n", argv[1]);
        std::printf("version: %u.%u block_sz: %u total_blks: %u chunks: %u\n",
                    result.info.major_version, result.info.minor_version,
                    result.info.block_sz, result.info.total_blks,
                    result.info.total_chunks);
        std::printf("scanned chunks: %zu blocks: %llu bytes: %llu\n",
                    result.chunks_seen,
                    static_cast<unsigned long long>(result.blocks_seen),
                    static_cast<unsigned long long>(
                        result.bytes_consumed));
        if (result.crc_chunk_present) {
            std::printf("crc32: computed=0x%08X expected=0x%08X\n",
                        result.computed_crc32, result.expected_crc32);
        }
        for (const sparse_verify::Issue& issue : result.issues) {
            std::printf("[%s] %s chunk=%zu offset=%llu: %s\n",
                        issue.fatal ? "ERROR" : "WARN",
                        sparse_verify::to_string(issue.code).data(),
                        issue.chunk_index,
                        static_cast<unsigned long long>(issue.file_offset),
                        issue.message);
        }
        std::printf("verdict: %s\n", result.ok() ? "ACCEPT" : "REJECT");
        return result.ok() ? 0 : 1;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "failed to open image: %s\n", ex.what());
        return 2;
    }
}
