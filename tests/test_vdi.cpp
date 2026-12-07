#include "vdi/vdi.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <random>
#include <string>

namespace {

using vdi::IByteMedia;
using vdi::ImageType;
using vdi::MemoryMedia;
using vdi::Uuid;
using vdi::VdiChain;
using vdi::VdiError;
using vdi::VdiImage;
using vdi::createImage;

int g_checks = 0;
int g_failures = 0;

#define CHECK_TRUE(cond)                                                       \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            std::cerr << "FAIL: " #cond " at " << __FILE__ << ':' << __LINE__ \
                      << '\n';                                                 \
        }                                                                      \
    } while (0)

#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        ++g_checks;                                                            \
        auto va_ = (a);                                                        \
        auto vb_ = (b);                                                        \
        if (!(va_ == vb_)) {                                                   \
            ++g_failures;                                                      \
            std::cerr << "FAIL: " #a " == " #b " at " << __FILE__ << ':'      \
                      << __LINE__ << '\n';                                     \
        }                                                                      \
    } while (0)

void checkThrows(const std::string& name,
                 const std::function<void()>& operation) {
    bool thrown = false;
    try {
        operation();
    } catch (const VdiError& e) {
        thrown = true;
        std::cout << "  expected error: " << e.what() << '\n';
    }
    ++g_checks;
    if (!thrown) {
        ++g_failures;
        std::cerr << "FAIL: " << name << " did not throw VdiError at "
                  << __FILE__ << ':' << __LINE__ << '\n';
    }
}

void putLe32(MemoryMedia& media, std::uint64_t offset, std::uint32_t value) {
    uint8_t raw[4] = {
        static_cast<uint8_t>(value),
        static_cast<uint8_t>(value >> 8),
        static_cast<uint8_t>(value >> 16),
        static_cast<uint8_t>(value >> 24),
    };
    media.writeAt(offset, raw, sizeof(raw));
}

std::shared_ptr<MemoryMedia> makeImage(ImageType type, std::uint32_t block_size,
                                       std::uint64_t virtual_size,
                                       const Uuid& image_uuid,
                                       const Uuid& parent_uuid = Uuid::zero()) {
    auto media = std::make_shared<MemoryMedia>();
    vdi::CreateOptions options;
    options.type = type;
    options.blockSize = block_size;
    options.virtualSize = virtual_size;
    options.imageUuid = image_uuid;
    options.parentUuid = parent_uuid;
    createImage(*media, options);
    return media;
}

std::vector<std::shared_ptr<IByteMedia>> asMedia(
    std::vector<std::shared_ptr<MemoryMedia>> memory_media) {
    std::vector<std::shared_ptr<IByteMedia>> out;
    out.reserve(memory_media.size());
    for (auto& media : memory_media) {
        out.push_back(media);
    }
    return out;
}

void assertBytesEqual(const std::vector<uint8_t>& a,
                      const std::vector<uint8_t>& b,
                      const std::string& name) {
    CHECK_EQ(a.size(), b.size());
    std::size_t first_bad = 0;
    bool equal = a.size() == b.size();
    if (equal) {
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (a[i] != b[i]) {
                equal = false;
                first_bad = i;
                break;
            }
        }
    }
    ++g_checks;
    if (!equal) {
        ++g_failures;
        std::cerr << "FAIL: byte mismatch in " << name << " first at offset "
                  << first_bad << " got " << static_cast<int>(a[first_bad])
                  << " want " << static_cast<int>(b[first_bad]) << '\n';
    }
}

std::vector<uint8_t> readWhole(VdiChain& chain) {
    std::vector<uint8_t> buffer(chain.virtualSize());
    std::uint64_t read =
        chain.readAt(0, buffer.data(), buffer.size());
    CHECK_EQ(read, buffer.size());
    return buffer;
}

void runCorruptHeaderTests() {
    std::cout << "[test] corrupt header interception\n";
    const std::uint32_t block_size = 1024;
    const std::uint64_t disk_size = 4096;
    const Uuid base_uuid = Uuid::make(1001);

    auto corrupt = [&](std::uint64_t offset, std::uint32_t value) {
        auto media = makeImage(ImageType::Dynamic, block_size, disk_size,
                               base_uuid);
        putLe32(*media, offset, value);
        checkThrows("corrupt header", [&] { VdiImage::open(media); });
    };

    corrupt(64, 0xDEADBEEF);                 // signature
    corrupt(68, 0x00010002);                 // version
    corrupt(76, 99);                         // image type
    corrupt(72, 64);                         // cbHeader too small
    corrupt(364, 1000);                      // non-power-of-two block size
    corrupt(452, disk_size + block_size);    // virtual size disagrees with blocks
    corrupt(340, 0);                         // zero BAT sector offset
    {
        // BAT offset moved into the header region is rejected structurally.
        auto media = makeImage(ImageType::Dynamic, block_size, disk_size,
                               base_uuid);
        putLe32(*media, 340, 0);
        putLe32(*media, 344, 1);
        checkThrows("BAT offset overlaps header",
                    [&] { VdiImage::open(media); });
    }

    {
        auto media = makeImage(ImageType::Dynamic, block_size, disk_size,
                               base_uuid);
        media->resize(256);                 // truncated medium
        checkThrows("truncated media", [&] { VdiImage::open(media); });
    }
    {
        auto media = makeImage(ImageType::Dynamic, block_size, disk_size,
                               base_uuid);
        putLe32(*media, 372 + 0, vdi::kBlockFree);
        putLe32(*media, 512, 7);            // BAT entry beyond block count
        checkThrows("bad BAT entry", [&] { VdiImage::open(media); });
    }
}

void runBrokenChainTests() {
    std::cout << "[test] chain linkage rejection\n";
    const std::uint32_t block_size = 1024;
    const std::uint64_t disk_size = 3072;
    const Uuid base_uuid = Uuid::make(1);
    const Uuid mid_uuid = Uuid::make(2);

    {
        auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                              base_uuid);
        auto child = makeImage(ImageType::Differencing, block_size, disk_size,
                               mid_uuid, Uuid::make(999));
        checkThrows("UUID break",
                    [&] { VdiChain::open(asMedia({base, child})); });
    }
    {
        auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                              base_uuid);
        auto child = makeImage(ImageType::Differencing, block_size, disk_size,
                               mid_uuid, base_uuid);
        // Rewrite the child's image UUID to collide with its parent,
        // producing a duplicated chain UUID (potential reference cycle).
        child->writeAt(380, base_uuid.bytes.data(), Uuid::kBytes);
        checkThrows("duplicate image UUID in chain",
                    [&] { VdiChain::open(asMedia({base, child})); });
    }
    {
        auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                              base_uuid);
        auto child = makeImage(ImageType::Differencing, block_size, disk_size,
                               mid_uuid, base_uuid);
        // Point the child's parent UUID at its own image UUID: a self loop.
        child->writeAt(412, mid_uuid.bytes.data(), Uuid::kBytes);
        checkThrows("self-referencing parent UUID loop",
                    [&] { VdiChain::open(asMedia({base, child})); });
    }
    {
        auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                              base_uuid);
        auto child = makeImage(ImageType::Differencing, block_size,
                               disk_size + block_size, mid_uuid, base_uuid);
        checkThrows("capacity mismatch",
                    [&] { VdiChain::open(asMedia({base, child})); });
    }
    {
        auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                              base_uuid);
        auto child = makeImage(ImageType::Differencing, block_size * 2,
                               disk_size, mid_uuid, base_uuid);
        checkThrows("block size mismatch",
                    [&] { VdiChain::open(asMedia({base, child})); });
    }
    {
        auto mid = makeImage(ImageType::Differencing, block_size, disk_size,
                             mid_uuid, base_uuid);
        checkThrows("differencing base",
                    [&] { VdiChain::open(asMedia({mid})); });
    }
}

} // namespace

namespace {

void runFixedBaseTest() {
    std::cout << "[test] fixed image base read/write\n";
    const std::uint32_t block_size = 512;
    const std::uint64_t disk_size = 1024;
    const Uuid base_uuid = Uuid::make(7);

    auto media = std::make_shared<MemoryMedia>();
    vdi::CreateOptions options;
    options.type = ImageType::Fixed;
    options.blockSize = block_size;
    options.virtualSize = disk_size;
    options.imageUuid = base_uuid;
    createImage(*media, options);

    auto image = VdiImage::open(media);
    CHECK_EQ(image->imageType(), ImageType::Fixed);
    CHECK_EQ(image->batEntry(0), 0u);
    CHECK_EQ(image->batEntry(1), 1u);

    auto chain = VdiChain::open(asMedia({media}));
    std::vector<uint8_t> reference(disk_size, 0);

    std::vector<uint8_t> payload(300);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>(0x40 + i);
    }
    chain.writeAt(400, payload.data(), payload.size());
    std::memcpy(reference.data() + 400, payload.data(), payload.size());
    assertBytesEqual(readWhole(chain), reference, "fixed partial write");
}

void runZeroBarrierTest() {
    std::cout << "[test] explicit zero barrier hides parent data\n";
    const std::uint32_t block_size = 512;
    const std::uint64_t disk_size = block_size * 2;
    const Uuid base_uuid = Uuid::make(11);
    const Uuid child_uuid = Uuid::make(12);

    auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                          base_uuid);
    auto child = makeImage(ImageType::Differencing, block_size, disk_size,
                           child_uuid, base_uuid);

    auto base_chain = VdiChain::open(asMedia({base}));
    std::vector<uint8_t> parent_data(block_size);
    for (std::size_t i = 0; i < parent_data.size(); ++i) {
        parent_data[i] = static_cast<uint8_t>(0xA0 ^ (i & 0x0F));
    }
    base_chain.writeAt(0, parent_data.data(), parent_data.size());

    auto chain = VdiChain::open(asMedia({base, child}));
    std::vector<uint8_t> observed(block_size, 0xCD);
    chain.readAt(0, observed.data(), observed.size());
    assertBytesEqual(observed, parent_data, "parent visible before barrier");

    std::vector<uint8_t> zeros(block_size, 0);
    chain.writeAt(0, zeros.data(), zeros.size());
    CHECK_EQ(chain.imageAt(1).batEntry(0), vdi::kBlockZero);

    std::vector<uint8_t> after_zero(block_size, 0xCD);
    chain.readAt(0, after_zero.data(), after_zero.size());
    assertBytesEqual(after_zero, zeros, "zero barrier blocks parent fall-through");

    // Rewriting parent bytes after the barrier must not resurrect history.
    std::vector<uint8_t> changed(block_size);
    for (std::size_t i = 0; i < changed.size(); ++i) {
        changed[i] = static_cast<uint8_t>(i + 1);
    }
    base_chain.writeAt(0, changed.data(), changed.size());
    std::vector<uint8_t> still_zero(block_size, 0xCD);
    chain.readAt(0, still_zero.data(), still_zero.size());
    assertBytesEqual(still_zero, zeros,
                     "parent mutation never resurrects behind zero barrier");
}

void runCowAndReuseTest() {
    std::cout << "[test] copy-on-write allocation and block reuse\n";
    const std::uint32_t block_size = 512;
    const std::uint64_t disk_size = block_size * 2;
    const Uuid base_uuid = Uuid::make(21);
    const Uuid child_uuid = Uuid::make(22);

    auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                          base_uuid);
    auto child = makeImage(ImageType::Differencing, block_size, disk_size,
                           child_uuid, base_uuid);

    auto base_chain = VdiChain::open(asMedia({base}));
    std::vector<uint8_t> parent(block_size, 0x5A);
    base_chain.writeAt(0, parent.data(), parent.size());

    auto chain = VdiChain::open(asMedia({base, child}));
    std::vector<uint8_t> patch(32);
    for (std::size_t i = 0; i < patch.size(); ++i) {
        patch[i] = static_cast<uint8_t>(i + 1);
    }
    chain.writeAt(100, patch.data(), patch.size());

    CHECK_TRUE(chain.imageAt(1).batEntry(0) != vdi::kBlockFree);
    CHECK_TRUE(chain.imageAt(1).batEntry(0) != vdi::kBlockZero);

    std::vector<uint8_t> expected = parent;
    std::memcpy(expected.data() + 100, patch.data(), patch.size());
    std::vector<uint8_t> actual(block_size);
    chain.readAt(0, actual.data(), actual.size());
    assertBytesEqual(actual, expected, "CoW preserves untouched parent bytes");

    // Deleting the block turns it into an explicit zero barrier and frees
    // the physical block so later allocations reuse it instead of growing.
    std::vector<uint8_t> zeros(block_size, 0);
    chain.writeAt(0, zeros.data(), zeros.size());
    CHECK_EQ(chain.imageAt(1).batEntry(0), vdi::kBlockZero);

    std::vector<uint8_t> revived(16, 0x77);
    chain.writeAt(8, revived.data(), revived.size());
    CHECK_EQ(chain.imageAt(1).batEntry(0), 0u);
    std::vector<uint8_t> reread(block_size, 0x11);
    chain.readAt(0, reread.data(), reread.size());
    std::vector<uint8_t> expected2(block_size, 0);
    std::memcpy(expected2.data() + 8, revived.data(), revived.size());
    assertBytesEqual(reread, expected2, "reused block starts from zero semantics");

    const auto media_size =
        chain.imageAt(1).media().size();
    const std::uint64_t max_without_reuse =
        chain.imageAt(1).dataOffset() + 2ull * block_size;
    CHECK_TRUE(media_size <= max_without_reuse);
}

void runThreeLayerRandomTest() {
    std::cout << "[test] three-layer chain randomized byte-for-byte compare\n";
    const std::uint32_t block_size = 512;
    const std::uint64_t disk_size = block_size * 5;
    const Uuid base_uuid = Uuid::make(31);
    const Uuid mid_uuid = Uuid::make(32);
    const Uuid top_uuid = Uuid::make(33);

    auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                          base_uuid);
    auto mid = makeImage(ImageType::Differencing, block_size, disk_size,
                         mid_uuid, base_uuid);
    auto top = makeImage(ImageType::Differencing, block_size, disk_size,
                         top_uuid, mid_uuid);

    std::vector<uint8_t> reference(static_cast<std::size_t>(disk_size), 0);
    std::mt19937 rng(0x4246983Fu);

    auto write_through = [&](VdiChain& chain) {
        for (int round = 0; round < 220; ++round) {
            const std::uint64_t offset = rng() % disk_size;
            const std::uint64_t max_len = std::min<std::uint64_t>(
                260, disk_size - offset);
            const std::uint64_t length = 1 + rng() % static_cast<unsigned>(max_len);

            std::vector<uint8_t> payload(static_cast<std::size_t>(length));
            const int mode = rng() % 5;
            for (std::size_t i = 0; i < payload.size(); ++i) {
                if (mode == 0) {
                    payload[i] = 0;                              // zeros
                } else if (mode == 1) {
                    payload[i] = static_cast<uint8_t>(rng());    // random
                } else {
                    payload[i] = static_cast<uint8_t>(0x30 + (i & 0x3F));
                }
            }

            chain.writeAt(offset, payload.data(), payload.size());
            std::memcpy(reference.data() + offset, payload.data(),
                        payload.size());

            if (round % 17 == 0) {
                assertBytesEqual(readWhole(chain), reference,
                                 "periodic whole-disk compare");
            }
        }
    };

    auto base_chain = VdiChain::open(asMedia({base}));
    write_through(base_chain);
    assertBytesEqual(readWhole(base_chain), reference, "base vs reference");

    auto mid_chain = VdiChain::open(asMedia({base, mid}));
    write_through(mid_chain);
    assertBytesEqual(readWhole(mid_chain), reference, "middle vs reference");

    auto top_chain = VdiChain::open(asMedia({base, mid, top}));
    write_through(top_chain);

    // Unaligned, multi-block read split across calls must still match.
    std::vector<uint8_t> streamed(static_cast<std::size_t>(disk_size));
    std::uint64_t cursor = 0;
    while (cursor < disk_size) {
        const std::uint64_t chunk =
            std::min<std::uint64_t>(97, disk_size - cursor);
        const std::uint64_t got =
            top_chain.readAt(cursor, streamed.data() + cursor, chunk);
        CHECK_EQ(got, chunk);
        cursor += chunk;
    }
    assertBytesEqual(streamed, reference, "streamed read vs reference");

    // Reopen every medium from its persisted bytes and compare again.
    auto reopened = VdiChain::open(asMedia({base, mid, top}));
    assertBytesEqual(readWhole(reopened), reference,
                     "reopened persisted chain vs reference");

    // Reads beyond the virtual capacity report zero and a zero-byte count.
    std::vector<uint8_t> tail(8, 0xEE);
    const std::uint64_t got =
        reopened.readAt(disk_size + 10, tail.data(), tail.size());
    CHECK_EQ(got, 0u);
    CHECK_TRUE(std::all_of(tail.begin(), tail.end(),
                           [](uint8_t b) { return b == 0; }));

    checkThrows("write past capacity", [&] {
        std::vector<uint8_t> one(1, 0x01);
        reopened.writeAt(disk_size, one.data(), one.size());
    });
}

void runHistoryResurrectionTest() {
    std::cout << "[test] deleted data never resurrects from parent\n";
    const std::uint32_t block_size = 512;
    const std::uint64_t disk_size = block_size * 2;
    const Uuid base_uuid = Uuid::make(41);
    const Uuid mid_uuid = Uuid::make(42);
    const Uuid top_uuid = Uuid::make(43);

    auto base = makeImage(ImageType::Dynamic, block_size, disk_size,
                          base_uuid);
    auto mid = makeImage(ImageType::Differencing, block_size, disk_size,
                         mid_uuid, base_uuid);
    auto top = makeImage(ImageType::Differencing, block_size, disk_size,
                         top_uuid, mid_uuid);

    std::vector<uint8_t> reference(static_cast<std::size_t>(disk_size), 0);

    auto base_chain = VdiChain::open(asMedia({base}));
    std::vector<uint8_t> base_payload(100);
    for (std::size_t i = 0; i < base_payload.size(); ++i) {
        base_payload[i] = static_cast<uint8_t>(0xAA ^ (i & 7));
    }
    base_chain.writeAt(10, base_payload.data(), base_payload.size());
    std::memcpy(reference.data() + 10, base_payload.data(),
                base_payload.size());

    auto mid_chain = VdiChain::open(asMedia({base, mid}));
    std::vector<uint8_t> mid_payload(50, 0xBB);
    mid_chain.writeAt(30, mid_payload.data(), mid_payload.size());
    std::memcpy(reference.data() + 30, mid_payload.data(),
                mid_payload.size());

    auto top_chain = VdiChain::open(asMedia({base, mid, top}));
    // Unaligned, cross-block zero delete covering parts of both blocks.
    const std::uint64_t delete_offset = block_size - 112;
    const std::uint64_t delete_length = 300;
    std::vector<uint8_t> deletion(static_cast<std::size_t>(delete_length), 0);
    top_chain.writeAt(delete_offset, deletion.data(), deletion.size());
    std::memset(reference.data() + delete_offset, 0,
                static_cast<std::size_t>(delete_length));

    // Block 1 is fully covered by the delete and must become a zero barrier;
    // block 0 retains untouched non-zero bytes and stays a normal CoW block.
    CHECK_TRUE(top_chain.imageAt(2).batEntry(0) != vdi::kBlockZero);
    CHECK_EQ(top_chain.imageAt(2).batEntry(1), vdi::kBlockZero);
    assertBytesEqual(readWhole(top_chain), reference,
                     "after delete vs linear reference");

    // Deleting the remainder of block 0 turns it into a zero barrier too.
    std::vector<uint8_t> rest_zero(static_cast<std::size_t>(delete_offset), 0);
    top_chain.writeAt(0, rest_zero.data(), rest_zero.size());
    std::memset(reference.data(), 0, static_cast<std::size_t>(delete_offset));
    CHECK_EQ(top_chain.imageAt(2).batEntry(0), vdi::kBlockZero);
    assertBytesEqual(readWhole(top_chain), reference,
                     "after full block-0 delete vs reference");

    // Mutating lower layers must not leak historical bytes through barriers.
    std::vector<uint8_t> noise(static_cast<std::size_t>(disk_size));
    std::mt19937 rng(7);
    for (auto& b : noise) {
        b = static_cast<uint8_t>(rng());
    }
    base_chain.writeAt(0, noise.data(), noise.size());
    mid_chain.writeAt(0, noise.data(), noise.size());

    auto final_chain = VdiChain::open(asMedia({base, mid, top}));
    assertBytesEqual(readWhole(final_chain), reference,
                     "lower-layer mutation cannot resurrect deleted bytes");
}

} // namespace

int main() {
    runCorruptHeaderTests();
    runBrokenChainTests();
    runFixedBaseTest();
    runZeroBarrierTest();
    runCowAndReuseTest();
    runThreeLayerRandomTest();
    runHistoryResurrectionTest();

    std::cout << "\n" << g_checks << " checks, " << g_failures
              << " failures\n";
    if (g_failures != 0) {
        return 1;
    }
    std::cout << "all VDI engine tests passed\n";
    return 0;
}
