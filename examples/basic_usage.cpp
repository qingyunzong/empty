#include <vmig/vmig.hpp>

#include <iostream>

int main() {
    using namespace vmig;

    MigrationConfig config;
    config.page_count = 64;
    config.page_size = kDefaultPageSize;
    config.initial_bandwidth_bytes_per_second = 1024.0 * 1024.0 * 1024.0;
    config.max_downtime = std::chrono::milliseconds(100);
    config.auto_converge = false;

    MigrationEngine engine(config);
    engine.sourceMemory().fillPattern(0x0123456789ABCDEFULL);

    GuestWriterConfig writer_config;
    writer_config.thread_count = 2;
    writer_config.shard_rounds_per_thread = 4;
    writer_config.hot_page_count = 2;

    ConcurrentGuestWriter writer(
        engine.sourceMemory(),
        engine.dirtyBitmap(),
        &engine.throttleGate(),
        writer_config);
    writer.start();

    MigrationResult result = engine.runPreCopy(&writer);
    writer.stop();

    std::cout << "phase=" << phaseName(result.phase)
              << " rounds=" << result.stats.precopy_rounds
              << " pages=" << result.verification.matched_pages
              << "/" << result.verification.page_count
              << " sha256_ok=" << result.verification.full_memory_digest_match
              << '\n';

    if (!result.ok || !result.verification.ok) {
        std::cerr << "migration failed: " << result.error << '\n';
        return 1;
    }
    return 0;
}
