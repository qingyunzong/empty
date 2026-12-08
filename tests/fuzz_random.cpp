#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "f2fs_readonly/parser.h"
#include "test_image.h"

int main(int argc, char** argv) {
    uint32_t iterations = 500;
    if (argc > 1) iterations = static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10));

    const auto baseline = f2fsro_test::make_valid_image();
    std::mt19937_64 rng(0xf2f52010u);
    std::uniform_int_distribution<size_t> byte_dist(
        0, baseline.bytes().size() - 1u);
    std::uniform_int_distribution<unsigned> value_dist(0u, 255u);
    std::uniform_int_distribution<unsigned> count_dist(1u, 96u);

    for (uint32_t iteration = 0; iteration < iterations; ++iteration) {
        std::vector<std::byte> bytes = baseline.bytes();
        const unsigned mutations = count_dist(rng);
        for (unsigned i = 0; i < mutations; ++i) {
            const size_t position = byte_dist(rng);
            bytes[position] = static_cast<std::byte>(value_dist(rng));
        }

        if ((iteration & 3u) == 0u) {
            const size_t cut = byte_dist(rng) + 1u;
            bytes.resize(cut);
        }

        f2fsro_test::VectorReader reader(bytes);
        f2fsro::Parser parser;
        const auto code = parser.parse(reader);
        if (code != f2fsro::ErrorCode::Ok &&
            code != f2fsro::ErrorCode::InvalidSuperblock &&
            code != f2fsro::ErrorCode::SuperblockMismatch &&
            code != f2fsro::ErrorCode::UnsupportedImage &&
            code != f2fsro::ErrorCode::TruncatedImage &&
            code != f2fsro::ErrorCode::ReaderError &&
            code != f2fsro::ErrorCode::InvalidCheckpointPack &&
            code != f2fsro::ErrorCode::CheckpointChecksum &&
            code != f2fsro::ErrorCode::NoValidCheckpoint &&
            code != f2fsro::ErrorCode::InvalidNat &&
            code != f2fsro::ErrorCode::InvalidNid &&
            code != f2fsro::ErrorCode::NidLoop &&
            code != f2fsro::ErrorCode::InvalidSit &&
            code != f2fsro::ErrorCode::OrphanSummary &&
            code != f2fsro::ErrorCode::ResourceLimit) {
            std::fprintf(stderr, "unexpected error code %d at iteration %u\n",
                         static_cast<int>(code), iteration);
            return EXIT_FAILURE;
        }
    }

    std::printf("random fuzz completed: %u iterations\n", iterations);
    return EXIT_SUCCESS;
}
