#include "webpguard/webp_guard.hpp"

#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

#include "riff_builder.hpp"

namespace {

long g_allocation_events = 0;
bool g_tracking = false;

}  // namespace

void* operator new(std::size_t size) {
    if (g_tracking) ++g_allocation_events;
    void* pointer = std::malloc(size == 0 ? 1 : size);
    if (pointer == nullptr) throw std::bad_alloc();
    return pointer;
}

void* operator new[](std::size_t size) {
    if (g_tracking) ++g_allocation_events;
    void* pointer = std::malloc(size == 0 ? 1 : size);
    if (pointer == nullptr) throw std::bad_alloc();
    return pointer;
}

void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

int main() {
    namespace t = webpguard::test;

    std::vector<std::uint8_t> chunks;
    auto vp8x = t::chunk("VP8X", t::vp8x_body(0x12, 200, 100));
    auto anim = t::chunk("ANIM", t::anim_body(0, 0));
    auto alph = t::chunk("ALPH", std::vector<std::uint8_t>{0});
    auto frame1 =
        t::chunk("ANMF", t::anmf_body(0, 0, 100, 100, 7, 0, t::vp8_body(100, 100)));
    auto frame2 =
        t::chunk("ANMF", t::anmf_body(100, 0, 100, 100, 9, 1, t::vp8l_body(100, 100),
                                      "VP8L"));
    for (const auto* part : {&vp8x, &anim, &alph, &frame1, &frame2}) {
        chunks.insert(chunks.end(), part->begin(), part->end());
    }
    std::vector<std::uint8_t> sample = t::riff_wrap(chunks);

    g_tracking = true;
    long before = g_allocation_events;
    webpguard::ParseResult result =
        webpguard::parse_webp(sample.data(), sample.size());
    long after = g_allocation_events;
    g_tracking = false;

    if (result.error != webpguard::ParseError::kOk) {
        std::fprintf(stderr, "expected valid sample, got %s\n",
                     webpguard::parse_error_name(result.error));
        return 1;
    }
    if (after != before) {
        std::fprintf(stderr, "parser performed %ld heap allocations\n", after - before);
        return 1;
    }

    std::vector<std::uint8_t> corrupted = sample;
    corrupted[20] ^= 0x5au;
    g_tracking = true;
    before = g_allocation_events;
    (void)webpguard::parse_webp(corrupted.data(), corrupted.size());
    after = g_allocation_events;
    g_tracking = false;
    if (after != before) {
        std::fprintf(stderr, "parser allocated on corrupted input\n");
        return 1;
    }

    std::printf("no-allocation checks passed, frames=%u\n",
                result.metadata.frame_count);
    return 0;
}
