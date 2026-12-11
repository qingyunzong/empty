#include "pslot/slot_database.hpp"

#include <cstdlib>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

struct Options {
    std::string directory;
    bool cycle_all_free = false;
    bool reset_all_allocated = false;
};

void print_report(const pslot::SlotDatabase& database, const char* stage) {
    const pslot::RecoveryReport& recovery = database.recovery_report();
    const pslot::IntegrityReport integrity = database.verify_integrity();
    std::cout << stage << " ok=" << (integrity.ok ? 1 : 0)
              << " slots=" << database.slot_count()
              << " allocated=" << database.allocated_count()
              << " free=" << database.free_count()
              << " bitmap_popcount=" << integrity.bitmap_popcount
              << " free_stack=" << integrity.free_stack_size
              << " checkpoint_loaded=" << (recovery.checkpoint_loaded ? 1 : 0)
              << " checkpoint_sequence=" << recovery.checkpoint_sequence
              << " replayed=" << recovery.wal_records_replayed
              << " skipped=" << recovery.wal_records_skipped
              << " scanned=" << recovery.wal_records_scanned
              << " truncated_bytes=" << recovery.torn_bytes_truncated << '\n';
}

Options parse_options(int argc, char** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--dir" && index + 1 < argc) {
            options.directory = argv[++index];
        } else if (argument == "--cycle-all") {
            options.cycle_all_free = true;
        } else if (argument == "--reset-all") {
            options.reset_all_allocated = true;
        } else if (argument == "--help" || argument == "-h") {
            std::cout << "usage: pslot_verify --dir DIR [--cycle-all] [--reset-all]\n";
            std::exit(0);
        } else {
            throw std::invalid_argument("unknown argument: " + argument);
        }
    }
    if (options.directory.empty()) {
        throw std::invalid_argument("--dir is required");
    }
    return options;
}

} // namespace

int main(int argc, char** argv) {
    try {
        const Options options = parse_options(argc, argv);

        pslot::Config config;
        config.directory = options.directory;
        config.slot_count = 0;
        config.checkpoint_every_records = 0;

        auto database = pslot::SlotDatabase::open(config);
        print_report(*database, "RECOVER");

        if (!database->verify_integrity().ok) {
            std::cerr << "integrity check failed after recovery\n";
            return 2;
        }

        if (options.cycle_all_free) {
            std::vector<std::uint64_t> free_slots;
            free_slots.reserve(static_cast<std::size_t>(database->free_count()));
            for (std::uint64_t slot = 0; slot < database->slot_count(); ++slot) {
                if (!database->is_allocated(slot)) {
                    free_slots.push_back(slot);
                }
            }
            const std::vector<std::uint64_t> newly_allocated =
                database->allocate_batch(free_slots.size());
            if (newly_allocated.size() != free_slots.size()) {
                std::cerr << "failed to allocate every recovered free slot\n";
                return 3;
            }
            if (database->allocated_count() != database->slot_count()) {
                std::cerr << "pool did not reach full allocation\n";
                return 4;
            }
            database->release_batch(newly_allocated);
            database->checkpoint();
            print_report(*database, "CYCLE_FREE");
        }

        if (options.reset_all_allocated) {
            const std::vector<std::uint64_t> allocated = database->allocated_slots();
            if (!allocated.empty()) {
                database->release_batch(allocated);
            }
            database->checkpoint();
            print_report(*database, "RESET_ALL");
        }

        if (!database->verify_integrity().ok) {
            std::cerr << "integrity check failed after verification actions\n";
            return 5;
        }

        database->close();
        auto reopened = pslot::SlotDatabase::open(config);
        print_report(*reopened, "REOPEN");
        if (!reopened->verify_integrity().ok) {
            std::cerr << "integrity check failed on reopen\n";
            return 6;
        }
        if (options.reset_all_allocated && reopened->allocated_count() != 0) {
            std::cerr << "reset did not persist as an empty pool\n";
            return 7;
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "pslot_verify error: " << error.what() << '\n';
        return 1;
    }
}
