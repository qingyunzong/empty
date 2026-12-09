#include "redolog/redolog.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace redolog;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

void put64(std::uint8_t* p, std::uint64_t v) { std::memcpy(p, &v, 8); }
void put32(std::uint8_t* p, std::uint32_t v) { std::memcpy(p, &v, 4); }

// Spec-compliant Bochs Redolog image builder.
struct Builder {
    std::uint64_t capacity_sectors = 0;
    std::string path;
    int fd = -1;

    struct Geometry {
        std::uint64_t num_extents;
        std::uint64_t catalog_bytes;
        std::uint64_t bitmap_sectors;
        std::uint64_t data_start_sector;
    };

    Geometry geometry() const {
        Geometry g;
        g.num_extents = (capacity_sectors + kExtentSectors - 1) / kExtentSectors;
        g.catalog_bytes =
            ((g.num_extents * 8 + kSectorBytes - 1) / kSectorBytes) * kSectorBytes;
        g.bitmap_sectors =
            ((g.num_extents + kBitmapBlockExtents - 1) / kBitmapBlockExtents) *
            kBitmapBlockExtents;
        g.data_start_sector =
            kHeaderBytes / kSectorBytes + g.catalog_bytes / kSectorBytes +
            g.bitmap_sectors;
        return g;
    }

    std::uint64_t extent_data_sector(const Geometry& g, std::uint64_t ext) const {
        return g.data_start_sector + ext * kExtentSectors;
    }

    void build(const std::string& file, std::uint64_t capacity,
               const std::vector<std::uint64_t>& present_extents) {
        capacity_sectors = capacity;
        path = file;
        fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        CHECK(fd >= 0);
        const Geometry g = geometry();

        std::uint8_t hdr[kHeaderBytes] = {};
        put64(hdr + 0, kMagic64);
        put32(hdr + 8, kVersion);
        put64(hdr + 16, capacity_sectors);
        put64(hdr + 24, g.catalog_bytes);
        put64(hdr + 32, g.bitmap_sectors);
        put32(hdr + 40, kExtentSectors);
        put32(hdr + 48, kGrain);
        put32(hdr + 64, static_cast<std::uint32_t>(g.num_extents));
        put32(hdr + 72, kHeaderBytes / kSectorBytes);
        CHECK(pwrite(fd, hdr, sizeof(hdr), 0) ==
              static_cast<ssize_t>(sizeof(hdr)));

        for (std::uint64_t ext : present_extents) {
            const std::uint64_t entry = extent_data_sector(g, ext);
            std::uint8_t buf[8];
            put64(buf, entry);
            CHECK(pwrite(fd, buf, 8, kHeaderBytes + ext * 8) == 8);

            const std::uint64_t bmp_index = ext;
            const std::uint64_t bmp_off =
                (g.data_start_sector - g.bitmap_sectors + bmp_index) *
                kSectorBytes;
            std::uint8_t bmp[kSectorBytes] = {};
            const std::uint32_t bits = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(kExtentSectors,
                                        capacity_sectors - ext * kExtentSectors));
            for (std::uint32_t bit = 0; bit < bits; ++bit) {
                bmp[bit >> 3] |= std::uint8_t(1u << (bit & 7u));
            }
            CHECK(pwrite(fd, bmp, sizeof(bmp), bmp_off) ==
                  static_cast<ssize_t>(sizeof(bmp)));

            std::vector<std::uint8_t> data(kExtentBytes);
            for (std::uint32_t s = 0; s < bits; ++s) {
                std::uint8_t* sec = data.data() + s * kSectorBytes;
                put64(sec, ext);
                put64(sec + 8, s);
                std::memset(sec + 16, static_cast<int>(ext * 7 + s) & 0xff,
                            kSectorBytes - 16);
            }
            CHECK(pwrite(fd, data.data(), data.size(),
                         extent_data_sector(g, ext) * kSectorBytes) ==
                  static_cast<ssize_t>(data.size()));
        }
    }

    void patch(std::int64_t offset, const void* buf, std::size_t len) {
        CHECK(pwrite(fd, buf, len, offset) == static_cast<ssize_t>(len));
    }

    void done() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    ~Builder() { done(); }
};

std::string tmp_path(const char* name) {
    const char* base = std::getenv("TMPDIR");
    std::string dir = base ? base : "/tmp";
    return dir + "/" + name;
}

void expect_reject(const std::string& path, Error wanted) {
    Error e = Error::None;
    Image img = Image::open_path(path, &e);
    if (img.is_open() || e != wanted) {
        std::printf("REJECT want=%d(%s) got=%d(%s)\n", static_cast<int>(wanted),
                    error_message(wanted), static_cast<int>(e),
                    error_message(e));
    }
    CHECK(!img.is_open());
    CHECK(e == wanted);
}

} // namespace

static void test_valid_reads() {
    const std::string p = tmp_path("rl_valid.img");
    const std::uint64_t cap = kExtentSectors * 4 + 123; // 4 full + tail extent
    Builder b;
    b.build(p, cap, {0, 2, 4});
    b.done();

    Error e = Error::None;
    Image img = Image::open_path(p, &e);
    CHECK(e == Error::None);
    CHECK(img.is_open());
    CHECK(img.info().capacity_bytes == cap * kSectorBytes);
    CHECK(img.info().num_extents == 5);
    CHECK(img.info().allocated_extents == 3);

    bool alloc = false;
    CHECK(img.sector_allocated(0, alloc) == Error::None && alloc);
    CHECK(img.sector_allocated(kExtentSectors, alloc) == Error::None && !alloc);
    CHECK(img.sector_allocated(2 * kExtentSectors + 9, alloc) == Error::None &&
          alloc);

    std::vector<std::uint8_t> buf(static_cast<std::size_t>(cap * kSectorBytes));
    CHECK(img.read(0, buf.data(), buf.size()) == Error::None);
    auto sector_ok = [&](std::uint64_t ext, std::uint32_t s) {
        const std::uint8_t* sec =
            buf.data() + (ext * kExtentSectors + s) * kSectorBytes;
        std::uint64_t got_ext, got_s;
        std::memcpy(&got_ext, sec, 8);
        std::memcpy(&got_s, sec + 8, 8);
        return got_ext == ext && got_s == s &&
               sec[16] == (static_cast<int>(ext * 7 + s) & 0xff);
    };
    CHECK(sector_ok(0, 0));
    CHECK(sector_ok(0, 100));
    CHECK(sector_ok(2, 4095));
    CHECK(sector_ok(4, 0));

    bool hole_zero = true;
    for (std::size_t i = 0; i < kExtentBytes; ++i) {
        if (buf[kExtentBytes + i] != 0) {
            hole_zero = false;
            break;
        }
    }
    CHECK(hole_zero);

    std::uint8_t small[37] = {};
    const std::uint64_t off = (kExtentSectors * 2 - 4) * kSectorBytes + 500;
    CHECK(img.read(off, small, sizeof(small)) == Error::None);
    CHECK(std::memcmp(small, buf.data() + off, sizeof(small)) == 0);

    CHECK(img.read(img.info().capacity_bytes - 1, small, 2) == Error::OutOfRange);
    CHECK(img.read(0, nullptr, 4) == Error::BadArgument);
    CHECK(img.read(0, small, 0) == Error::None);
    bool dummy = true;
    CHECK(img.sector_allocated(cap, dummy) == Error::OutOfRange);
}

static void test_rejections() {
    const std::string p = tmp_path("rl_corrupt.img");
    const std::uint64_t cap = kExtentSectors * 3;

    {
        int f = ::open(p.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        CHECK(f >= 0);
        std::uint8_t z[10] = {};
        CHECK(write(f, z, sizeof(z)) == 10);
        ::close(f);
        expect_reject(p, Error::TruncatedHeader);
    }

    {
        Builder b;
        b.build(p, cap, {0});
        std::uint8_t bad[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        b.patch(0, bad, 8);
        b.done();
        expect_reject(p, Error::BadMagic);
    }
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint32_t v = 9;
        b.patch(8, &v, 4);
        b.done();
        expect_reject(p, Error::UnsupportedVersion);
    }
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint32_t v = 2;
        b.patch(48, &v, 4);
        b.done();
        expect_reject(p, Error::UnsupportedGrain);
    }
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint32_t v = 2048;
        b.patch(40, &v, 4);
        b.done();
        expect_reject(p, Error::UnsupportedExtentSize);
    }
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint32_t v = 1;
        b.patch(72, &v, 4);
        b.done();
        expect_reject(p, Error::UnsupportedHeaderSize);
    }
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint32_t v = 7;
        b.patch(64, &v, 4);
        b.done();
        expect_reject(p, Error::GeometryMismatch);
    }
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint64_t v = 16;
        b.patch(24, &v, 8);
        b.done();
        expect_reject(p, Error::GeometryMismatch);
    }
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint64_t v = std::uint64_t(1) << 62;
        b.patch(32, &v, 8);
        b.done();
        expect_reject(p, Error::GeometryMismatch);
    }

    // Two catalog entries pointing at the same physical extent (double alias).
    {
        Builder b;
        b.build(p, cap, {0, 1});
        auto g = b.geometry();
        std::uint64_t alias = b.extent_data_sector(g, 0);
        b.patch(kHeaderBytes + 1 * 8, &alias, 8);
        b.done();
        expect_reject(p, Error::CatalogAlias);
    }
    // Catalog entry pointing into the metadata region.
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint64_t meta = 2; // header sector
        b.patch(kHeaderBytes, &meta, 8);
        b.done();
        expect_reject(p, Error::CatalogOutOfRange);
    }
    // Misaligned extent offset.
    {
        Builder b;
        b.build(p, cap, {0});
        auto g = b.geometry();
        std::uint64_t crooked = g.data_start_sector + 7;
        b.patch(kHeaderBytes, &crooked, 8);
        b.done();
        // The shifted extent no longer fits inside the file.
        expect_reject(p, Error::CatalogOutOfRange);
    }
    // Extent shifted inside the file but overlapping another entry: both
    // claim overlapping sector windows, which the slot check rejects.
    {
        Builder b;
        b.build(p, cap, {0, 1});
        auto g = b.geometry();
        std::uint64_t shifted = b.extent_data_sector(g, 0) + 256;
        b.patch(kHeaderBytes + 1 * 8, &shifted, 8);
        b.done();
        expect_reject(p, Error::CatalogAlias);
    }
    // Catalog entry beyond EOF: truncated tail extent.
    {
        Builder b;
        b.build(p, cap, {0});
        auto g = b.geometry();
        std::uint64_t far = g.data_start_sector + 50 * kExtentSectors;
        b.patch(kHeaderBytes, &far, 8);
        b.done();
        expect_reject(p, Error::CatalogOutOfRange);
    }
    // File truncated in the metadata region.
    {
        Builder b;
        b.build(p, cap, {0});
        b.done();
        int f = ::open(p.c_str(), O_RDWR);
        CHECK(f >= 0);
        CHECK(ftruncate(f, 2048) == 0);
        ::close(f);
        expect_reject(p, Error::TruncatedImage);
    }

    // Bitmap size large enough to wrap the 64-bit data-start calculation.
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint64_t v = std::uint64_t(1) << 63;
        b.patch(32, &v, 8);
        b.done();
        expect_reject(p, Error::GeometryMismatch);
    }
    // Catalog size large enough to overflow when multiplied by 8.
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint64_t v = std::uint64_t(1) << 62;
        b.patch(24, &v, 8);
        b.done();
        expect_reject(p, Error::GeometryMismatch);
    }
    // Capacity whose extent/catalog arithmetic would overflow.
    {
        Builder b;
        b.build(p, cap, {0});
        std::uint64_t v = std::numeric_limits<std::uint64_t>::max();
        b.patch(16, &v, 8);
        b.done();
        Error e = Error::None;
        Image img = Image::open_path(p, &e);
        CHECK(!img.is_open());
        CHECK(e == Error::GeometryOverflow || e == Error::GeometryMismatch);
    }
}

static void test_concurrency() {
    const std::string p = tmp_path("rl_conc.img");
    const std::uint64_t cap = kExtentSectors * 8 + 77;
    Builder b;
    b.build(p, cap, {0, 1, 3, 4, 6, 7});
    b.done();

    Error e = Error::None;
    Image img = Image::open_path(p, &e);
    CHECK(e == Error::None);

    std::vector<std::uint8_t> reference(static_cast<std::size_t>(cap * kSectorBytes));
    CHECK(img.read(0, reference.data(), reference.size()) == Error::None);

    std::atomic<int> mismatches{0};
    constexpr int kThreads = 8;
    constexpr int kIterations = 200;
    std::vector<std::thread> pool;
    for (int t = 0; t < kThreads; ++t) {
        pool.emplace_back([&, t] {
            std::mt19937_64 rng(static_cast<std::uint64_t>(t) * 1000003);
            std::vector<std::uint8_t> local(16 * 1024);
            for (int it = 0; it < kIterations; ++it) {
                const std::uint64_t total = cap * kSectorBytes;
                const std::uint64_t off = rng() % total;
                const std::size_t len =
                    1 + static_cast<std::size_t>(rng() % local.size());
                const std::size_t take = static_cast<std::size_t>(
                    std::min<std::uint64_t>(len, total - off));
                if (img.read(off, local.data(), take) != Error::None) {
                    ++mismatches;
                    continue;
                }
                if (std::memcmp(local.data(), reference.data() + off, take) !=
                    0) {
                    ++mismatches;
                }
            }
        });
    }
    for (auto& th : pool) {
        th.join();
    }
    CHECK(mismatches.load() == 0);
}

static void test_sparse_large() {
    // ~100 GiB virtual disk, only two extents materialized: catalog is small,
    // file stays sparse and open must remain millisecond-fast.
    const std::string p = tmp_path("rl_sparse.img");
    const std::uint64_t ext_count = 50000;
    const std::uint64_t cap = ext_count * kExtentSectors;
    Builder b;
    b.build(p, cap, {0, ext_count - 1});
    b.done();

    timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    Error e = Error::None;
    Image img = Image::open_path(p, &e);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    CHECK(e == Error::None);
    CHECK(img.info().allocated_extents == 2);
    const double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 +
                      (t1.tv_nsec - t0.tv_nsec) / 1.0e6;
    std::printf("sparse open: %.2f ms (%zu extents)\n", ms,
                static_cast<std::size_t>(ext_count));
    CHECK(ms < 1000.0);

    bool a = false;
    CHECK(img.sector_allocated(0, a) == Error::None && a);
    CHECK(img.sector_allocated(kExtentSectors, a) == Error::None && !a);
    CHECK(img.sector_allocated(kExtentSectors + 5, a) == Error::None && !a);
    CHECK(img.sector_allocated((ext_count - 1) * kExtentSectors, a) ==
          Error::None && a);
    std::uint8_t one[16] = {0xde, 0xad};
    CHECK(img.read((ext_count - 1) * kExtentBytes, one, sizeof(one)) ==
          Error::None);
    std::uint64_t tail_ext = 0;
    std::memcpy(&tail_ext, one, 8);
    CHECK(tail_ext == ext_count - 1);
    std::uint8_t fill[2] = {0, 0};
    CHECK(img.read((ext_count - 1) * kExtentBytes + 16, fill, 2) == Error::None);
    const std::uint8_t want_fill =
        static_cast<std::uint8_t>((ext_count - 1) * 7);
    CHECK(fill[0] == want_fill && fill[1] == want_fill);
}

static void test_memory_cap() {
    // Declared geometry demands a catalog beyond the bounded working set.
    const std::string p = tmp_path("rl_hugegeom.img");
    const std::uint64_t ext_count = 2'000'000; // 16 MiB catalog
    const std::uint64_t cap = ext_count * kExtentSectors;
    Builder b;
    b.capacity_sectors = cap;
    b.path = p;
    b.fd = ::open(p.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(b.fd >= 0);
    auto g = b.geometry();
    std::uint8_t hdr[kHeaderBytes] = {};
    put64(hdr + 0, kMagic64);
    put32(hdr + 8, kVersion);
    put64(hdr + 16, cap);
    put64(hdr + 24, g.catalog_bytes);
    put64(hdr + 32, g.bitmap_sectors);
    put32(hdr + 40, kExtentSectors);
    put32(hdr + 48, kGrain);
    put32(hdr + 64, static_cast<std::uint32_t>(g.num_extents));
    put32(hdr + 72, kHeaderBytes / kSectorBytes);
    CHECK(pwrite(b.fd, hdr, sizeof(hdr), 0) ==
          static_cast<ssize_t>(sizeof(hdr)));
    // Make the metadata region physically present so the rejection is the
    // working-memory cap rather than a truncation complaint.
    const off_t meta_bytes =
        static_cast<off_t>(g.data_start_sector * kSectorBytes);
    CHECK(ftruncate(b.fd, meta_bytes) == 0);
    b.done();
    expect_reject(p, Error::NoMemory);
}

static void test_fuzz_no_crash() {
    const std::string good = tmp_path("rl_fuzz_base.img");
    const std::string p = tmp_path("rl_fuzz.img");
    const std::uint64_t cap = kExtentSectors * 3 + 5;
    Builder b;
    b.build(good, cap, {0, 2});
    b.done();

    std::mt19937_64 rng(0x5eed);
    for (int iter = 0; iter < 300; ++iter) {
        std::string data;
        {
            int f = ::open(good.c_str(), O_RDONLY);
            CHECK(f >= 0);
            struct stat st;
            CHECK(fstat(f, &st) == 0);
            data.resize(static_cast<std::size_t>(st.st_size));
            std::size_t got = 0;
            while (got < data.size()) {
                ssize_t n = ::read(f, data.data() + got, data.size() - got);
                CHECK(n > 0);
                got += static_cast<std::size_t>(n);
            }
            ::close(f);
        }
        const int mutations = 1 + static_cast<int>(rng() % 8);
        for (int m = 0; m < mutations; ++m) {
            const std::size_t pos =
                static_cast<std::size_t>(rng() % data.size());
            data[pos] = static_cast<char>(rng());
        }
        int f = ::open(p.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
        CHECK(f >= 0);
        std::size_t put = 0;
        while (put < data.size()) {
            ssize_t n = ::write(f, data.data() + put, data.size() - put);
            CHECK(n > 0);
            put += static_cast<std::size_t>(n);
        }
        ::close(f);

        Error e = Error::None;
        Image img = Image::open_path(p, &e);
        if (img.is_open()) {
            std::vector<std::uint8_t> scratch(4096);
            const std::uint64_t total = img.info().capacity_bytes;
            if (total > 0) {
                const std::uint64_t off = rng() % total;
                const std::size_t take = static_cast<std::size_t>(
                    std::min<std::uint64_t>(scratch.size(), total - off));
                img.read(off, scratch.data(), take);
            }
        }
    }
}

static void test_tail_and_partial() {
    const std::string p = tmp_path("rl_tail.img");

    // Capacity whose last extent is only partially used.
    const std::uint64_t cap = kExtentSectors + 37;
    Builder b;
    b.build(p, cap, {0, 1});
    b.done();

    Error e = Error::None;
    Image img = Image::open_path(p, &e);
    CHECK(e == Error::None);
    CHECK(img.info().num_extents == 2);

    // Reading the full virtual capacity must not touch the unused tail.
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(cap * kSectorBytes));
    CHECK(img.read(0, buf.data(), buf.size()) == Error::None);

    // The 37 valid tail sectors carry data; beyond the virtual size is rejected.
    bool a = false;
    CHECK(img.sector_allocated(kExtentSectors + 36, a) == Error::None && a);
    CHECK(img.sector_allocated(cap, a) == Error::OutOfRange);

    // Truncating the file so the last extent's data block is incomplete must
    // be rejected at open rather than producing a mapping into nothing.
    {
        int f = ::open(p.c_str(), O_RDWR);
        CHECK(f >= 0);
        struct stat st;
        CHECK(fstat(f, &st) == 0);
        CHECK(ftruncate(f, st.st_size - 64) == 0);
        ::close(f);
        expect_reject(p, Error::CatalogOutOfRange);
    }
}

int main() {
    test_valid_reads();
    test_rejections();
    test_tail_and_partial();
    test_concurrency();
    test_sparse_large();
    test_memory_cap();
    test_fuzz_no_crash();
    if (g_failures == 0) {
        std::printf("all redolog tests passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", g_failures);
    return 1;
}
