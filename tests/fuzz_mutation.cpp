#include "fixture.hpp"

#include "sqlite_recovery/sqlite_recovery.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Rng {
    std::uint64_t state;

    std::uint64_t next() {
        state ^= state << 13u;
        state ^= state >> 7u;
        state ^= state << 17u;
        return state;
    }

    std::uint32_t below(std::uint32_t limit) {
        return limit == 0u ? 0u : static_cast<std::uint32_t>(next() % limit);
    }
};

std::uint32_t read_be32(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return (static_cast<std::uint32_t>(bytes[offset]) << 24u) |
           (static_cast<std::uint32_t>(bytes[offset + 1u]) << 16u) |
           (static_cast<std::uint32_t>(bytes[offset + 2u]) << 8u) |
           static_cast<std::uint32_t>(bytes[offset + 3u]);
}

void write_be16(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint16_t value) {
    if (offset + 2u <= bytes.size()) {
        bytes[offset] = static_cast<std::uint8_t>(value >> 8u);
        bytes[offset + 1u] = static_cast<std::uint8_t>(value);
    }
}

void write_be32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    if (offset + 4u <= bytes.size()) {
        bytes[offset] = static_cast<std::uint8_t>(value >> 24u);
        bytes[offset + 1u] = static_cast<std::uint8_t>(value >> 16u);
        bytes[offset + 2u] = static_cast<std::uint8_t>(value >> 8u);
        bytes[offset + 3u] = static_cast<std::uint8_t>(value);
    }
}

void mutate(std::vector<std::uint8_t>& bytes, Rng& rng, std::uint32_t page_size) {
    const std::uint32_t page_count =
        static_cast<std::uint32_t>(bytes.size() / page_size);
    const std::uint32_t mutation_count = 1u + rng.below(24u);
    for (std::uint32_t n = 0; n < mutation_count; ++n) {
        const std::uint32_t page = 1u + rng.below(std::max(1u, page_count));
        const std::size_t base =
            (static_cast<std::size_t>(page) - 1u) * page_size;
        const std::uint32_t header = page == 1u ? 100u : 0u;
        switch (rng.below(12u)) {
        case 0: {
            if (!bytes.empty()) {
                bytes[static_cast<std::size_t>(rng.below(static_cast<std::uint32_t>(
                    std::min<std::size_t>(bytes.size(), 0xffffffffu))))] = static_cast<std::uint8_t>(rng.next());
            }
            break;
        }
        case 1:
            write_be16(bytes, base + header + 3u, static_cast<std::uint16_t>(rng.next()));
            break;
        case 2:
            write_be16(bytes, base + header + 5u, static_cast<std::uint16_t>(rng.next()));
            break;
        case 3:
            write_be16(bytes, base + header + 1u, static_cast<std::uint16_t>(rng.next()));
            break;
        case 4: {
            const std::uint16_t count = static_cast<std::uint16_t>(
                std::min<std::uint32_t>(32u, (rng.next() % 18u)));
            for (std::uint16_t i = 0; i < count; ++i) {
                write_be16(bytes, base + header + 8u + static_cast<std::size_t>(i) * 2u,
                           static_cast<std::uint16_t>(rng.next() % page_size));
            }
            break;
        }
        case 5:
            write_be16(bytes, base + header + 3u, static_cast<std::uint16_t>(rng.next() % 100u));
            break;
        case 6: {
            const std::size_t at = base + header + 8u + rng.below(64u);
            if (at < bytes.size()) {
                bytes[at] = static_cast<std::uint8_t>(rng.next());
            }
            break;
        }
        case 7: {
            const std::size_t at = base + rng.below(page_size - 10u);
            if (at + 9u < bytes.size()) {
                for (unsigned i = 0; i < 8u; ++i) {
                    bytes[at + i] = 0xffu;
                }
                bytes[at + 8u] = static_cast<std::uint8_t>(rng.next());
            }
            break;
        }
        case 8: {
            const std::size_t at = base + header + 8u +
                                   rng.below(std::min<std::uint32_t>(64u, page_size - header - 10u));
            if (at + 4u < bytes.size()) {
                write_be32(bytes, at, static_cast<std::uint32_t>(rng.next()));
            }
            break;
        }
        case 9:
            if (page <= page_count) {
                const std::size_t at = base + rng.below(page_size - 4u);
                write_be32(bytes, at, static_cast<std::uint32_t>(rng.next()));
            }
            break;
        case 10: {
            const std::size_t at = base + header;
            if (at < bytes.size()) {
                static constexpr std::uint8_t types[] = {2u, 5u, 10u, 13u, 0u, 255u};
                bytes[at] = types[rng.below(6u)];
            }
            break;
        }
        case 11: {
            if (bytes.size() > page_size + 1u) {
                const std::size_t cut = 100u + rng.below(
                    static_cast<std::uint32_t>(std::min<std::size_t>(bytes.size() - 101u, 0xffffffffu)));
                if (rng.below(8u) == 0u) {
                    bytes.resize(cut);
                }
            }
            break;
        }
        }
    }
}

struct FuzzCounters {
    std::uint64_t opens = 0;
    std::uint64_t open_failures = 0;
    std::uint64_t scan_failures = 0;
    std::uint64_t page_failures = 0;
    std::uint64_t cell_failures = 0;
    std::uint64_t payload_failures = 0;
    std::uint64_t successful_records = 0;
    std::uint64_t walk_failures = 0;
};

void exercise(std::vector<std::uint8_t> bytes, FuzzCounters& counters) {
    auto db = sqlite_recovery::Database::open_memory(std::move(bytes));
    if (!db.ok()) {
        ++counters.open_failures;
        return;
    }
    ++counters.opens;

    auto scan = db.value().scan_pages();
    if (!scan.ok()) {
        ++counters.scan_failures;
    }
    if (db.value().cache_bytes() > sqlite_recovery::kMaxCacheBytes) {
        std::cerr << "cache budget violated during fuzzing\n";
    }

    for (std::uint32_t page = 1u; page <= db.value().page_count(); ++page) {
        auto btree = db.value().btree_page(page);
        if (!btree.ok()) {
            ++counters.page_failures;
            continue;
        }
        for (std::uint16_t i = 0; i < btree.value().cell_count; ++i) {
            auto cell = db.value().cell(btree.value(), i);
            if (!cell.ok()) {
                ++counters.cell_failures;
                continue;
            }
            auto payload = db.value().payload(cell.value());
            if (!payload.ok()) {
                ++counters.payload_failures;
                continue;
            }
            auto record = db.value().record(cell.value());
            if (!record.ok()) {
                ++counters.payload_failures;
            } else {
                ++counters.successful_records;
            }
        }
    }

    sqlite_recovery::WalkOptions options;
    options.continue_after_cell_error = true;
    options.continue_after_page_error = true;
    for (std::uint32_t root : {2u, 9u}) {
        auto walk = sqlite_recovery::walk_table(db.value(), root, {}, options);
        if (!walk.ok()) {
            ++counters.walk_failures;
        }
    }
    for (std::uint32_t root : {3u, 10u}) {
        auto walk = sqlite_recovery::walk_index(db.value(), root, {}, options);
        if (!walk.ok()) {
            ++counters.walk_failures;
        }
    }
    auto schema = sqlite_recovery::read_schema(db.value(), options);
    if (!schema.ok()) {
        ++counters.walk_failures;
    }
}

} // namespace

int main(int argc, char** argv) {
    std::uint64_t iterations = 1000u;
    std::uint64_t seed = 0x5eedu;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument == "--iterations" && i + 1 < argc) {
            iterations = std::stoull(argv[++i]);
        } else if (argument == "--seed" && i + 1 < argc) {
            seed = std::stoull(argv[++i], nullptr, 0);
        }
    }

    const auto baseline = fixture::build_main();
    const auto clean = baseline.image.bytes();
    Rng rng{seed == 0u ? 1u : seed};
    FuzzCounters counters;

    for (std::uint64_t iteration = 0; iteration < iterations; ++iteration) {
        std::vector<std::uint8_t> mutated = clean;
        mutate(mutated, rng, baseline.image.page_size);
        exercise(std::move(mutated), counters);
    }

    std::cout << "fuzz iterations=" << iterations << " opens=" << counters.opens
              << " open_failures=" << counters.open_failures
              << " scan_failures=" << counters.scan_failures
              << " page_failures=" << counters.page_failures
              << " cell_failures=" << counters.cell_failures
              << " payload_failures=" << counters.payload_failures
              << " walk_failures=" << counters.walk_failures
              << " records=" << counters.successful_records << '\n';
    return 0;
}
