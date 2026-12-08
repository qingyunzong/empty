#include "sb/sequence_wal_engine.hpp"

#include <filesystem>
#include <iostream>
#include <string>

using namespace sb;

int main() {
    SequenceBarrier barrier;
    const Sequence first = barrier.allocate();
    const Sequence second = barrier.allocate();

    barrier.publish(second);
    std::cout << "After publishing sequence " << second
              << " first: visible=" << barrier.visible() << '\n';

    barrier.publish(first);
    std::cout << "After publishing sequence " << first
              << " second: visible=" << barrier.visible() << '\n';

    SequenceWalEngine engine(std::make_unique<MemoryWalSink>());
    engine.submit_put("user:1", "Alice");
    engine.submit_put("user:2", "Bob");
    engine.submit_delete("user:1");

    const SequenceSnapshot snapshot = engine.read_snapshot();
    std::cout << "In-memory snapshot sequence=" << snapshot.sequence
              << ", live keys=" << snapshot.values.size() << '\n';
    for (const auto& [key, value] : snapshot.values) {
        std::cout << "  " << key << " = " << value << '\n';
    }

    const std::filesystem::path wal_path =
        std::filesystem::current_path() / "sequence_barrier_demo.wal";
    {
        auto file_engine = SequenceWalEngine::open_file(wal_path);
        file_engine->submit_put("crash:key", "durable-value");
    }

    RecoveryOutcome recovered = SequenceWalEngine::recover_from_file(wal_path);
    const SequenceSnapshot recovered_snapshot = recovered.engine->read_snapshot();
    std::cout << "Replayed WAL applied=" << recovered.report.stats.applied
              << ", crash:key=" << recovered_snapshot.values.at("crash:key")
              << '\n';

    std::error_code error;
    std::filesystem::remove(wal_path, error);
    return 0;
}
