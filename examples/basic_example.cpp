#include "ps/ps_kernel.hpp"

#include <iostream>
#include <string>

int main(int argc, char** argv) {
    ps::Config config;
    config.directory = argc > 1 ? std::string(argv[1]) : "ps-example-data";

    {
        auto store = ps::PersistentSkipList::open(config);
        const ps::Seq first = store->put(1001, "hello, persistent skip list");
        store->put(1002, std::string("binary\0value", 12));
        const ps::CheckpointReport checkpoint = store->checkpoint();
        std::cout << "wrote sequence " << first << ", checkpoint anchored at "
                  << checkpoint.anchor_sequence << " with " << checkpoint.live_entries
                  << " entries\n";
        store->close();
    }

    auto recovered = ps::PersistentSkipList::open(config);
    std::cout << "recovered key 1001: " << recovered->get(1001).value_or("<missing>") << '\n';
    std::cout << "recovery took " << recovered->recovery_report().recovery_milliseconds()
              << " ms; snapshot anchor=" << recovered->recovery_report().snapshot_anchor
              << "; replayed=" << recovered->recovery_report().wal_records_replayed << '\n';
    recovered->close();
    return 0;
}
