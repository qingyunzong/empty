#include "draid/draid.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <iostream>
#include <set>
#include <string>
#include <vector>

using namespace draid;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                                 \
    do {                                                                                \
        ++g_checks;                                                                     \
        if (!(condition)) {                                                             \
            ++g_failures;                                                               \
            std::cerr << "CHECK failed: " << __FILE__ << ':' << __LINE__ << " " #condition \
                      << '\n';                                                          \
        }                                                                               \
    } while (false)

#define CHECK_EQ(actual, expected)                                                      \
    do {                                                                                \
        ++g_checks;                                                                     \
        const auto actual_value = (actual);                                             \
        const auto expected_value = (expected);                                         \
        if (!(actual_value == expected_value)) {                                        \
            ++g_failures;                                                               \
            std::cerr << "CHECK_EQ failed: " << __FILE__ << ':' << __LINE__              \
                      << " " #actual " == " #expected << '\n';                          \
        }                                                                               \
    } while (false)

std::uint64_t test_splitmix64(std::uint64_t& state) {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t value = state;
    value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31U);
}

void fill_pattern(std::vector<std::uint8_t>& data, std::uint64_t seed) {
    std::uint64_t state = seed;
    for (std::size_t index = 0; index < data.size(); ++index) {
        const std::uint64_t random = test_splitmix64(state);
        data[index] = static_cast<std::uint8_t>(random >> ((index & 7U) * 8U));
    }
}

Config make_config(std::uint32_t data_columns, std::uint32_t parity_columns,
                   std::uint32_t spare_columns, std::uint32_t disk_count,
                   std::uint64_t chunk_bytes = 64,
                   std::uint32_t row_periods = 4,
                   std::uint64_t seed = 0xDA1D20261207ULL) {
    Config config;
    config.data_columns = data_columns;
    config.parity_columns = parity_columns;
    config.spare_columns = spare_columns;
    config.disk_count = disk_count;
    config.chunk_bytes = chunk_bytes;
    config.stripe_count = static_cast<std::uint64_t>(disk_count) * row_periods;
    config.seed = seed;
    return config;
}

void test_gf_codec_all_erasures() {
    std::cout << "[test] GF(2^8) P=1/2/3 exhaustive erasure recovery\n";
    for (std::uint32_t parity = 1; parity <= 3; ++parity) {
        const std::vector<std::uint32_t> data_columns_cases = {1U, 4U, 8U};
        for (std::uint32_t data_columns : data_columns_cases) {
            const std::uint64_t chunk_bytes = 37;
            RaidZCodec codec(data_columns, parity, chunk_bytes);
            const std::uint32_t width = data_columns + parity;

            std::vector<std::vector<byte_t>> original(width);
            for (std::uint32_t slot = 0; slot < width; ++slot) {
                original[slot].resize(static_cast<std::size_t>(chunk_bytes));
                for (std::size_t byte = 0; byte < chunk_bytes; ++byte) {
                    original[slot][byte] = static_cast<byte_t>(
                        static_cast<std::uint32_t>(slot * 73U + byte * 19U +
                                                   parity * 11U) &
                        0xFFU);
                }
            }

            std::vector<std::vector<byte_t>> parity_chunks;
            codec.encode_parity(
                std::vector<std::vector<byte_t>>(original.begin(),
                                                 original.begin() +
                                                     data_columns),
                parity_chunks);
            for (std::uint32_t p = 0; p < parity; ++p) {
                original[data_columns + p] = parity_chunks[p];
            }
            CHECK(codec.verify_stripe(original, data_columns));

            const std::uint32_t mask_count = 1U << width;
            for (std::uint32_t mask = 1; mask < mask_count; ++mask) {
                std::uint32_t erased_count = 0;
                for (std::uint32_t slot = 0; slot < width; ++slot) {
                    if ((mask & (1U << slot)) != 0U) {
                        ++erased_count;
                    }
                }
                if (erased_count == 0U || erased_count > parity) {
                    continue;
                }

                auto damaged = original;
                for (std::uint32_t slot = 0; slot < width; ++slot) {
                    if ((mask & (1U << slot)) != 0U) {
                        damaged[slot].clear();
                    }
                }
                CHECK(codec.decode_stripe(damaged, data_columns));
                for (std::uint32_t slot = 0; slot < width; ++slot) {
                    CHECK_EQ(damaged[slot], original[slot]);
                }
            }
        }
    }
}

struct LayoutCase {
    std::uint32_t D;
    std::uint32_t P;
    std::uint32_t S;
    std::uint32_t C;
};

void test_permutation_invariants_and_balance() {
    std::cout << "[test] deterministic ring permutation invariants and balance\n";
    const std::vector<LayoutCase> cases = {
        {4, 1, 1, 8},
        {8, 2, 1, 16},
        {6, 3, 2, 12},
        {3, 2, 2, 7},
        {1, 1, 1, 3},
        {12, 3, 3, 24},
        {5, 2, 1, 9},
        {2, 3, 1, 6},
        {4, 1, 0, 8},
    };

    for (const LayoutCase& test_case : cases) {
        const Config config = make_config(test_case.D, test_case.P, test_case.S,
                                          test_case.C, 64, 4,
                                          0x12345678ULL + test_case.C);
        PermutationMap layout(config);
        const std::uint32_t active = test_case.D + test_case.P;
        const std::uint32_t width = active + test_case.S;

        const auto table = layout.ring_table();
        CHECK_EQ(table.size(), static_cast<std::size_t>(test_case.C));
        for (std::uint32_t row = 0; row < test_case.C; ++row) {
            const auto disks = layout.stripe_disks(static_cast<row_t>(row));
            CHECK_EQ(disks.size(), static_cast<std::size_t>(width));
            std::set<disk_id_t> active_disks;
            std::set<disk_id_t> all_disks;
            for (std::uint32_t slot = 0; slot < width; ++slot) {
                CHECK(disks[slot] < test_case.C);
                CHECK(all_disks.insert(disks[slot]).second);
                if (slot < active) {
                    CHECK(active_disks.insert(disks[slot]).second);
                }
            }
            CHECK_EQ(active_disks.size(), static_cast<std::size_t>(active));
            CHECK_EQ(all_disks.size(), static_cast<std::size_t>(width));
            CHECK_EQ(table[row], disks);
        }

        PermutationMap repeated(config);
        CHECK(repeated.ring_table() == table);

        const RoleLoad ring_load = layout.role_counts(test_case.C);
        std::uint64_t spare_min = std::numeric_limits<std::uint64_t>::max();
        std::uint64_t spare_max = 0;
        for (disk_id_t disk = 0; disk < test_case.C; ++disk) {
            CHECK_EQ(ring_load.data[disk], static_cast<std::uint64_t>(test_case.D));
            CHECK_EQ(ring_load.parity[disk], static_cast<std::uint64_t>(test_case.P));
            CHECK_EQ(ring_load.spare[disk], static_cast<std::uint64_t>(test_case.S));
            spare_min = std::min(spare_min, ring_load.spare[disk]);
            spare_max = std::max(spare_max, ring_load.spare[disk]);
        }
        CHECK_EQ(spare_min, spare_max);

        const RoleLoad full_load = layout.role_counts(config.stripe_count);
        const std::uint64_t periods = config.stripe_count / test_case.C;
        for (disk_id_t disk = 0; disk < test_case.C; ++disk) {
            CHECK_EQ(full_load.data[disk], periods * test_case.D);
            CHECK_EQ(full_load.parity[disk], periods * test_case.P);
            CHECK_EQ(full_load.spare[disk], periods * test_case.S);
        }
        std::cout << "  D=" << test_case.D << " P=" << test_case.P
                  << " S=" << test_case.S << " C=" << test_case.C
                  << " spare_load=[" << spare_min << "," << spare_max << "]\n";

        std::set<std::pair<disk_id_t, std::uint64_t>> physical_slices;
        for (row_t row = 0; row < config.stripe_count; ++row) {
            for (std::uint32_t slot = 0; slot < width; ++slot) {
                const SliceLocation location = layout.locate_slot(row, slot);
                CHECK(physical_slices.insert({location.disk, location.slice_index}).second);

                const auto inverse =
                    layout.locate_physical_slice(location.disk, location.slice_index);
                CHECK(inverse.has_value());
                if (inverse.has_value()) {
                    CHECK_EQ(inverse->row, row);
                    CHECK_EQ(inverse->slot, slot);
                    CHECK_EQ(inverse->slice_start, location.slice_start);
                }

                const auto byte_inverse = layout.locate_physical_byte(
                    location.disk, location.slice_start);
                CHECK(byte_inverse.has_value());
                if (byte_inverse.has_value()) {
                    CHECK_EQ(byte_inverse->row, row);
                    CHECK_EQ(byte_inverse->slot, slot);
                }
            }

            for (std::uint32_t data_column = 0; data_column < test_case.D;
                 ++data_column) {
                const offset_t logical_offset =
                    (row * test_case.D + data_column) * config.chunk_bytes;
                const auto full_range =
                    layout.map_logical_range(logical_offset, config.chunk_bytes);
                CHECK_EQ(full_range.size(), 1U);
                if (full_range.size() == 1U) {
                    CHECK_EQ(full_range[0].disk,
                             layout.locate_data_chunk(row, data_column).disk);
                    CHECK_EQ(full_range[0].disk_offset,
                             layout.locate_data_chunk(row, data_column).slice_start);
                    CHECK_EQ(full_range[0].length, config.chunk_bytes);
                }

                const offset_t partial_start = logical_offset + 7U;
                const offset_t partial_length = config.chunk_bytes - 13U;
                const auto partial_range =
                    layout.map_logical_range(partial_start, partial_length);
                CHECK_EQ(partial_range.size(), 1U);
                if (partial_range.size() == 1U) {
                    CHECK_EQ(partial_range[0].chunk_offset, 7U);
                    CHECK_EQ(partial_range[0].length, partial_length);
                    CHECK_EQ(partial_range[0].logical_offset, partial_start);
                }
            }
        }

        for (disk_id_t disk = 0; disk < test_case.C; ++disk) {
            const std::uint64_t count = layout.disk_slice_count(disk);
            for (std::uint64_t slice = 0; slice < count; ++slice) {
                CHECK(layout.locate_physical_slice(disk, slice).has_value());
            }
        }
    }
}

std::unique_ptr<DraidVolume> make_filled_volume(const Config& config,
                                                std::uint64_t seed,
                                                std::vector<std::uint8_t>* original) {
    auto volume = std::make_unique<DraidVolume>(config);
    const std::size_t capacity = static_cast<std::size_t>(volume->logical_capacity());
    original->assign(capacity, 0);
    fill_pattern(*original, seed);
    CHECK(volume->write_logical(0, original->data(), original->size()));

    std::vector<std::uint8_t> read_back(capacity, 0);
    CHECK(volume->read_logical(0, read_back.data(), read_back.size()));
    CHECK(read_back == *original);
    return volume;
}

void expect_full_volume_bytes(const DraidVolume& volume,
                              const std::vector<std::uint8_t>& original,
                              const std::string& label) {
    std::vector<std::uint8_t> actual(original.size(), 0);
    CHECK(volume.read_logical(0, actual.data(), actual.size()));
    if (actual != original) {
        ++g_failures;
        std::cerr << "byte mismatch after " << label << '\n';
        for (std::size_t index = 0; index < original.size(); ++index) {
            if (actual[index] != original[index]) {
                std::cerr << "first mismatch at byte " << index
                          << " expected=" << static_cast<unsigned>(original[index])
                          << " actual=" << static_cast<unsigned>(actual[index]) << '\n';
                break;
            }
        }
    }
}

void test_variable_length_partial_write_and_zero_fill() {
    std::cout << "[test] variable-length crossing partial write and zero fill\n";
    Config config = make_config(4, 2, 1, 8, 16, 2, 0xABCDEFULL);
    DraidVolume volume(config);
    const std::size_t capacity = static_cast<std::size_t>(volume.logical_capacity());
    std::vector<std::uint8_t> whole(capacity, 0);

    const offset_t offset = 10;
    const std::size_t length = 23;
    std::vector<std::uint8_t> write_buffer(length);
    for (std::size_t index = 0; index < length; ++index) {
        write_buffer[index] = static_cast<std::uint8_t>(0xA0U + index);
        whole[offset + index] = write_buffer[index];
    }

    CHECK(volume.write_logical(offset, write_buffer.data(), length));
    std::vector<std::uint8_t> read_back(capacity, 0);
    CHECK(volume.read_logical(0, read_back.data(), read_back.size()));
    CHECK(read_back == whole);

    std::vector<std::uint8_t> short_read(13, 0xEE);
    CHECK(volume.read_logical(32, short_read.data(), short_read.size()));
    for (std::size_t index = 0; index < short_read.size(); ++index) {
        CHECK_EQ(short_read[index], whole[32 + index]);
    }
}

void test_single_disk_parallel_rebuild_matrix() {
    std::cout << "[test] single-disk distributed spare rebuild across parameters\n";
    const std::vector<LayoutCase> cases = {
        {4, 1, 1, 8},
        {6, 2, 2, 12},
        {8, 2, 2, 16},
        {6, 3, 2, 12},
    };

    for (const LayoutCase& test_case : cases) {
        Config config = make_config(test_case.D, test_case.P, test_case.S,
                                    test_case.C, 64, 4,
                                    0x777000ULL + test_case.C * 31U);
        std::vector<std::uint8_t> original;
        auto volume = make_filled_volume(config, config.seed ^ 0x55ULL, &original);

        const disk_id_t failed_disk =
            static_cast<disk_id_t>((test_case.C / 2U + test_case.D) % test_case.C);
        volume->fail_disk(failed_disk);

        RebuildReport report = volume->rebuild(4);
        CHECK(report.ok);
        CHECK(report.passes == 1U);
        CHECK(report.rows_repaired > 0U);
        CHECK(report.slots_reconstructed > 0U);
        CHECK(report.bytes_written > 0U);

        const std::uint32_t active = test_case.D + test_case.P;
        std::uint64_t remapped_active_slices = 0;
        for (row_t row = 0; row < config.stripe_count; ++row) {
            for (std::uint32_t slot = 0; slot < active; ++slot) {
                if (volume->layout().disk_at(row, slot) != failed_disk) {
                    continue;
                }
                const std::uint32_t replacement =
                    volume->takeover().replacement_slot(row, slot);
                CHECK(replacement != kInvalidSlot);
                CHECK(replacement >= active);
                CHECK(replacement < test_case.D + test_case.P + test_case.S);
                const disk_id_t replacement_disk =
                    volume->layout().disk_at(row, replacement);
                CHECK(replacement_disk != failed_disk);
                CHECK(!volume->backend().is_failed(replacement_disk));
                ++remapped_active_slices;
            }
        }
        CHECK_EQ(remapped_active_slices,
                 (config.stripe_count / test_case.C) * active);
        CHECK_EQ(report.slots_reconstructed, remapped_active_slices);

        expect_full_volume_bytes(*volume, original, "single disk rebuild");
        std::cout << "  D=" << test_case.D << " P=" << test_case.P
                  << " S=" << test_case.S << " C=" << test_case.C
                  << " repaired_rows=" << report.rows_repaired
                  << " slots=" << report.slots_reconstructed << '\n';
    }
}

void test_two_concurrent_disk_failures() {
    std::cout << "[test] two concurrent disk failures and parallel rebuild\n";
    const LayoutCase test_case{8, 2, 2, 16};
    Config config = make_config(test_case.D, test_case.P, test_case.S,
                               test_case.C, 64, 6, 0x99887766ULL);
    std::vector<std::uint8_t> original;
    auto volume = make_filled_volume(config, 0x123456789ULL, &original);

    const disk_id_t first_failed = 3;
    const disk_id_t second_failed = 13;
    volume->fail_disk(first_failed);
    volume->fail_disk(second_failed);

    RebuildOptions options;
    options.workers = 4;
    RebuildReport report = volume->rebuild(options.workers, options);
    CHECK(report.ok);
    CHECK_EQ(report.passes, 1ULL);
    CHECK(report.rows_repaired > 0U);

    const std::uint32_t active = test_case.D + test_case.P;
    for (row_t row = 0; row < config.stripe_count; ++row) {
        std::set<std::uint32_t> used_spare_slots;
        for (std::uint32_t slot = 0; slot < active; ++slot) {
            const disk_id_t base_disk = volume->layout().disk_at(row, slot);
            if (base_disk != first_failed && base_disk != second_failed) {
                continue;
            }
            const std::uint32_t replacement =
                volume->takeover().replacement_slot(row, slot);
            CHECK(replacement != kInvalidSlot);
            CHECK(replacement >= active);
            CHECK(used_spare_slots.insert(replacement).second);
            const disk_id_t replacement_disk =
                volume->layout().disk_at(row, replacement);
            CHECK(replacement_disk != first_failed);
            CHECK(replacement_disk != second_failed);
        }
    }

    expect_full_volume_bytes(*volume, original, "two concurrent failures");
    std::cout << "  repaired_rows=" << report.rows_repaired
              << " slots=" << report.slots_reconstructed
              << " bytes=" << report.bytes_written << '\n';
}

void test_second_failure_during_rebuild() {
    std::cout << "[test] second disk failure injected midway through rebuild\n";
    const LayoutCase test_case{6, 2, 2, 12};
    Config config = make_config(test_case.D, test_case.P, test_case.S,
                                test_case.C, 64, 8, 0x4242424242ULL);
    std::vector<std::uint8_t> original;
    auto volume = make_filled_volume(config, 0xABCDEF0123ULL, &original);

    const disk_id_t first_failed = 4;
    const disk_id_t second_failed = 9;
    volume->fail_disk(first_failed);

    std::atomic<std::uint32_t> row_callbacks{0};
    std::atomic<bool> second_fault_injected{false};
    RebuildOptions options;
    options.workers = 1;
    options.on_row_completed = [&](row_t row, std::uint64_t completed_rows,
                                   std::uint64_t total_rows) {
        (void)row;
        (void)completed_rows;
        (void)total_rows;
        if (row_callbacks.fetch_add(1, std::memory_order_acq_rel) == 24U) {
            second_fault_injected.store(true, std::memory_order_release);
            volume->fail_disk(second_failed);
        }
    };

    RebuildReport report = volume->rebuild(options.workers, options);
    CHECK(second_fault_injected.load());
    CHECK(report.ok);
    CHECK(report.passes >= 2U);
    CHECK(report.failed_disks.size() == 2U);

    expect_full_volume_bytes(*volume, original, "mid-rebuild second failure");
    std::cout << "  passes=" << report.passes
              << " scanned_rows=" << report.rows_scanned
              << " repaired_row_events=" << report.rows_repaired
              << " slots=" << report.slots_reconstructed << '\n';
}

void test_parallel_second_failure_during_rebuild() {
    std::cout << "[test] 4-worker rebuild with second fault injected mid-flight\n";
    const LayoutCase test_case{6, 2, 2, 12};
    Config config = make_config(test_case.D, test_case.P, test_case.S,
                                test_case.C, 64, 16, 0x5151515151ULL);
    std::vector<std::uint8_t> original;
    auto volume = make_filled_volume(config, 0x778899AABBCCULL, &original);

    const disk_id_t first_failed = 5;
    const disk_id_t second_failed = 10;
    volume->fail_disk(first_failed);

    std::atomic<std::uint32_t> row_callbacks{0};
    std::atomic<bool> second_fault_injected{false};
    RebuildOptions options;
    options.workers = 4;
    options.on_row_completed = [&](row_t row, std::uint64_t completed_rows,
                                   std::uint64_t total_rows) {
        (void)row;
        (void)completed_rows;
        (void)total_rows;
        if (row_callbacks.fetch_add(1, std::memory_order_acq_rel) == 15U) {
            second_fault_injected.store(true, std::memory_order_release);
            volume->fail_disk(second_failed);
        }
    };

    RebuildReport report = volume->rebuild(options.workers, options);
    CHECK(second_fault_injected.load());
    CHECK(report.ok);
    CHECK(report.passes >= 2U);
    CHECK(report.worker_count == 4U);

    expect_full_volume_bytes(*volume, original, "parallel mid-rebuild second failure");
    std::cout << "  passes=" << report.passes
              << " repaired_row_events=" << report.rows_repaired
              << " slots=" << report.slots_reconstructed << '\n';
}

void test_invalid_parameters_rejected() {
    std::cout << "[test] invalid geometry rejection\n";
    auto expect_throw = [](Config config) {
        bool thrown = false;
        try {
            PermutationMap map(config);
            (void)map;
        } catch (const DraidError&) {
            thrown = true;
        }
        return thrown;
    };
    Config too_wide = make_config(4, 1, 1, 5);
    CHECK(expect_throw(too_wide));
    Config bad_p = make_config(4, 4, 1, 10);
    CHECK(expect_throw(bad_p));
    Config zero_d = make_config(0, 1, 1, 8);
    CHECK(expect_throw(zero_d));

    Config zero_spare = make_config(4, 2, 0, 8);
    PermutationMap zero_spare_map(zero_spare);
    CHECK_EQ(zero_spare_map.width(), 6U);
    const RoleLoad zero_spare_load = zero_spare_map.role_counts(8);
    for (disk_id_t disk = 0; disk < 8; ++disk) {
        CHECK_EQ(zero_spare_load.spare[disk], 0ULL);
    }

    DraidVolume zero_spare_volume(zero_spare);
    zero_spare_volume.fail_disk(2);
    bool rebuild_without_spare_threw = false;
    try {
        zero_spare_volume.rebuild(1);
    } catch (const DraidError&) {
        rebuild_without_spare_threw = true;
    }
    CHECK(rebuild_without_spare_threw);
}

} // namespace

int main() {
    try {
        test_gf_codec_all_erasures();
        test_permutation_invariants_and_balance();
        test_variable_length_partial_write_and_zero_fill();
        test_single_disk_parallel_rebuild_matrix();
        test_two_concurrent_disk_failures();
        test_second_failure_during_rebuild();
        test_parallel_second_failure_during_rebuild();
        test_invalid_parameters_rejected();
    } catch (const std::exception& error) {
        std::cerr << "FATAL: " << error.what() << '\n';
        return 2;
    }

    std::cout << "\n checks=" << g_checks << " failures=" << g_failures << '\n';
    if (g_failures != 0) {
        return 1;
    }
    std::cout << "All dRAID tests passed.\n";
    return 0;
}
