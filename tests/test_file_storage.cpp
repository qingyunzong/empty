#include "test_framework.hpp"

#include <cstdio>
#include <memory>
#include <string>

#include "drbdal/al_cache.hpp"
#include "drbdal/bitmap.hpp"
#include "drbdal/storage.hpp"
#include "drbdal/transaction_log.hpp"

namespace {

std::string tempAlPath() {
    return std::string(::getenv("TMPDIR") != nullptr ? ::getenv("TMPDIR")
                                                      : "/tmp") +
           "/drbdal_al_persist_test.bin";
}

}  // namespace

TEST_CASE(file_storage_survives_close_and_reopen) {
    const std::string path = tempAlPath();
    std::remove(path.c_str());
    const uint32_t ring_slots = 8u;
    {
        auto storage = drbdal::FileAlStorage::create(path, ring_slots);
        std::shared_ptr<drbdal::IAlStorage> backend =
            std::make_shared<drbdal::FileAlStorage>(std::move(storage));
        auto log = std::make_shared<drbdal::AlTransactionLog>(
            backend,
            ring_slots);
        log->initialize();
        drbdal::AlLruCache cache(4u, log);
        for (uint64_t extent = 1u; extent <= 4u; ++extent) {
            CHECK_EQ(cache.tryAcquire(extent).status, drbdal::AlStatus::Ok);
        }
    }

    {
        auto storage = drbdal::FileAlStorage::open(path);
        std::shared_ptr<drbdal::IAlStorage> backend =
            std::make_shared<drbdal::FileAlStorage>(std::move(storage));
        auto log = std::make_shared<drbdal::AlTransactionLog>(
            backend,
            ring_slots);
        log->open();
        drbdal::AlLruCache cache(4u, log);
        drbdal::OutOfSyncBitmap bitmap(8u * drbdal::kExtentBlocks);
        drbdal::RecoveryResult result = cache.recoverAndMark(bitmap);
        CHECK_EQ(result.active_extents.size(), 4u);
        CHECK_EQ(bitmap.dirtyCount(),
                 4u * static_cast<uint64_t>(drbdal::kExtentBlocks));
    }
    std::remove(path.c_str());
}
