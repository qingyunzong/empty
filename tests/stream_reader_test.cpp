#include "chunkio/stream_reader.hpp"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

using chunkio::Error;
using chunkio::Status;
using chunkio::StreamReader;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "CHECK failed: %s (%s:%d)\n", #cond,          \
                         __FILE__, __LINE__);                                  \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

void appendU32LE(std::vector<std::byte>& out, std::uint32_t value) {
    for (unsigned i = 0; i < 4U; ++i) {
        const auto shift = 8U * i;
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
    }
}

std::vector<std::byte> makePayload(std::size_t size, std::uint8_t seed) {
    std::vector<std::byte> data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::byte>(
            (seed + static_cast<std::uint8_t>(i)) & 0xFFU);
    }
    return data;
}

void appendLeaf(std::vector<std::byte>& out, std::uint32_t id,
                const std::vector<std::byte>& payload) {
    appendU32LE(out, id);
    appendU32LE(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    if ((payload.size() & 1U) == 1U) {
        out.push_back(std::byte{0});
    }
}

std::vector<std::byte> makeLeaf(std::uint32_t id,
                                const std::vector<std::byte>& payload) {
    std::vector<std::byte> out;
    appendLeaf(out, id, payload);
    return out;
}

std::vector<std::byte> makeList(std::uint32_t list_id,
                                const std::vector<std::byte>& body) {
    std::vector<std::byte> out;
    appendU32LE(out, chunkio::fourCc('L', 'I', 'S', 'T'));
    const std::uint32_t inner_size =
        static_cast<std::uint32_t>(body.size()) + 4U;
    appendU32LE(out, inner_size);
    appendU32LE(out, list_id);
    out.insert(out.end(), body.begin(), body.end());
    if ((inner_size & 1U) == 1U) {
        out.push_back(std::byte{0});
    }
    return out;
}

class Pump {
public:
    Pump(StreamReader& reader, const std::vector<std::byte>& data,
         std::size_t feed_size)
        : reader_(reader), data_(data), feed_size_(feed_size) {}

    template <typename Op>
    auto run(Op&& op)
        -> std::invoke_result_t<Op&, StreamReader&> {
        while (true) {
            auto last = op(reader_);
            const Error err = [&] {
                using T = std::remove_cvref_t<decltype(last)>;
                if constexpr (std::is_same_v<T, Status>) {
                    return last.error;
                } else {
                    return last.status.error;
                }
            }();
            if (err != Error::NeedData) {
                return last;
            }
            if (cursor_ >= data_.size()) {
                return last;
            }
            const std::size_t n =
                std::min(feed_size_, data_.size() - cursor_);
            reader_.feedZeroCopy(
                std::span<const std::byte>(data_.data() + cursor_, n));
            cursor_ += n;
        }
    }

    [[nodiscard]] std::size_t fedBytes() const noexcept { return cursor_; }

private:
    StreamReader& reader_;
    const std::vector<std::byte>& data_;
    std::size_t feed_size_;
    std::size_t cursor_ = 0;
};

void test_odd_payload_alignment() {
    std::vector<std::byte> stream;
    appendLeaf(stream, chunkio::fourCc('f', 'm', 't', ' '),
               makePayload(3, 10));
    appendLeaf(stream, chunkio::fourCc('d', 'a', 't', 'a'),
               makePayload(4, 20));

    const std::size_t feed_sizes[] = {1, 2, 3, 7, stream.size()};
    for (std::size_t feed_size : feed_sizes) {
        StreamReader reader;
        Pump pump(reader, stream, feed_size);

        auto h1 = pump.run([](StreamReader& r) { return r.readChunkHeader(); });
        CHECK(h1.ok());
        CHECK(h1.value.payload_size == 3);

        auto p1 = pump.run(
            [](StreamReader& r) { return r.readBytes(3); });
        CHECK(p1.ok());
        CHECK(p1.value == makePayload(3, 10));

        auto aligned =
            pump.run([](StreamReader& r) { return r.alignEven(); });
        CHECK(aligned.ok());
        CHECK((reader.streamPosition() & 1U) == 0U);

        auto h2 = pump.run([](StreamReader& r) { return r.readChunkHeader(); });
        CHECK(h2.ok());
        CHECK(h2.value.id == chunkio::fourCc('d', 'a', 't', 'a'));
        CHECK(h2.value.payload_size == 4);

        auto p2 = pump.run(
            [](StreamReader& r) { return r.readBytes(4); });
        CHECK(p2.ok());
        CHECK(p2.value == makePayload(4, 20));
        CHECK(reader.bufferedBytes() == 0);
    }
}

void test_misaligned_header_without_skip() {
    std::vector<std::byte> stream;
    appendLeaf(stream, chunkio::fourCc('f', 'm', 't', ' '),
               makePayload(3, 1));
    appendLeaf(stream, chunkio::fourCc('d', 'a', 't', 'a'),
               makePayload(2, 2));

    StreamReader reader;
    reader.feedZeroCopy(std::span<const std::byte>(stream));
    CHECK(reader.readChunkHeader().ok());
    CHECK(reader.readBytes(3).ok());

    auto misaligned = reader.readChunkHeader();
    CHECK(misaligned.ok());
    CHECK(misaligned.value.id != chunkio::fourCc('d', 'a', 't', 'a'));

    StreamReader strict;
    strict.feedZeroCopy(std::span<const std::byte>(stream));
    CHECK(strict.readChunkHeader().ok());
    CHECK(strict.readBytes(3).ok());
    CHECK(strict.alignEven().ok());
    auto h2 = strict.readChunkHeader();
    CHECK(h2.ok());
    CHECK(h2.value.id == chunkio::fourCc('d', 'a', 't', 'a'));
}

void test_invalid_padding_byte() {
    std::vector<std::byte> stream;
    appendLeaf(stream, chunkio::fourCc('f', 'm', 't', ' '),
               makePayload(3, 1));
    stream[4U + 4U + 3U] = std::byte{0x7F};

    StreamReader reader;
    reader.feedZeroCopy(std::span<const std::byte>(stream));
    CHECK(reader.readChunkHeader().ok());
    CHECK(reader.readBytes(3).ok());
    CHECK(reader.alignEven().error == Error::InvalidPadding);

    StreamReader relaxed;
    relaxed.feedZeroCopy(std::span<const std::byte>(stream));
    CHECK(relaxed.readChunkHeader().ok());
    CHECK(relaxed.readBytes(3).ok());
    CHECK(relaxed.alignEven(false).ok());
    CHECK((relaxed.streamPosition() & 1U) == 0U);
}

void test_child_cannot_cross_parent_boundary() {
    std::vector<std::byte> child =
        makeLeaf(chunkio::fourCc('c', 'h', 'l', 'd'), makePayload(10, 7));
    std::vector<std::byte> list =
        makeList(chunkio::fourCc('L', '0', '0', '1'), child);

    StreamReader full;
    full.feedZeroCopy(std::span<const std::byte>(list));
    auto outer = full.readChunkHeader();
    CHECK(outer.ok());
    const bool outer_odd = (outer.value.payload_size & 1U) == 1U;
    CHECK(full.beginContainer(outer.value.payload_size, outer_odd).ok());
    CHECK(full.readU32LE().ok());
    auto inner = full.readChunkHeader();
    CHECK(inner.ok());
    CHECK(full.beginContainer(inner.value.payload_size, false).ok());
    CHECK(full.readBytes(10).ok());
    CHECK(full.endContainer().ok());
    CHECK(full.endContainer().ok());

    const std::uint32_t shrunk =
        static_cast<std::uint32_t>(outer.value.payload_size - 2U);
    list[4] = static_cast<std::byte>(shrunk & 0xFFU);
    list[5] = static_cast<std::byte>((shrunk >> 8U) & 0xFFU);
    list[6] = static_cast<std::byte>((shrunk >> 16U) & 0xFFU);
    list[7] = static_cast<std::byte>((shrunk >> 24U) & 0xFFU);

    StreamReader broken;
    broken.feedZeroCopy(std::span<const std::byte>(list));
    auto bad_outer = broken.readChunkHeader();
    CHECK(bad_outer.ok());
    const bool bad_odd = (bad_outer.value.payload_size & 1U) == 1U;
    CHECK(broken.beginContainer(bad_outer.value.payload_size, bad_odd).ok());
    CHECK(broken.readU32LE().ok());
    auto bad_inner = broken.readChunkHeader();
    CHECK(bad_inner.ok());
    CHECK(broken
              .beginContainer(bad_inner.value.payload_size,
                              (bad_inner.value.payload_size & 1U) == 1U)
              .error == Error::OutOfContainer);
}

void test_unclosed_container_rejected() {
    std::vector<std::byte> child =
        makeLeaf(chunkio::fourCc('c', 'h', 'l', 'd'), makePayload(4, 1));
    std::vector<std::byte> list =
        makeList(chunkio::fourCc('L', '0', '0', '2'), child);

    StreamReader reader;
    reader.feedZeroCopy(std::span<const std::byte>(list));
    auto outer = reader.readChunkHeader();
    CHECK(outer.ok());
    CHECK(reader.beginContainer(outer.value.payload_size, false).ok());
    CHECK(reader.readU32LE().ok());
    auto inner = reader.readChunkHeader();
    CHECK(inner.ok());
    CHECK(reader.beginContainer(inner.value.payload_size, false).ok());
    CHECK(reader.endContainer().error == Error::UnclosedContainer);

    CHECK(reader.readBytes(inner.value.payload_size).ok());
    CHECK(reader.endContainer().ok());
    CHECK(reader.endContainer().ok());
}

void test_depth_limit() {
    StreamReader reader(2);
    CHECK(reader.beginContainer(64, false).ok());
    CHECK(reader.beginContainer(32, false).ok());
    CHECK(reader.beginContainer(16, false).error == Error::TooDeep);
}

void test_huge_and_wrapping_sizes_are_rejected() {
    constexpr std::uint64_t kMax =
        std::numeric_limits<std::uint64_t>::max();

    StreamReader oversized;
    oversized.feedZeroCopy(std::span<const std::byte>{});
    CHECK(oversized.beginContainer(kMax, true).error ==
          Error::OutOfContainer);
    CHECK(oversized.containerDepth() == 0);

    std::vector<std::byte> tiny;
    appendU32LE(tiny, chunkio::fourCc('o', 'n', 'e', ' '));
    appendU32LE(tiny, 4U);
    appendU32LE(tiny, 0U);
    StreamReader bounded;
    bounded.feedZeroCopy(std::span<const std::byte>(tiny));
    auto header = bounded.readChunkHeader();
    CHECK(header.ok());
    CHECK(bounded.beginContainer(header.value.payload_size, false).ok());
    CHECK(bounded.skip(kMax - 1U).error == Error::OutOfContainer);
    CHECK(bounded.readU64LE().status.error == Error::OutOfContainer);
    CHECK(bounded.containerDepth() == 1);
}

void test_need_data_is_stateless_and_retryable() {
    std::vector<std::byte> stream;
    appendU32LE(stream, 0xDEADBEEFU);

    StreamReader reader;
    CHECK(reader.readU32LE().status.error == Error::NeedData);
    CHECK(reader.streamPosition() == 0);

    reader.feedZeroCopy(std::span<const std::byte>(stream.data(), 2));
    CHECK(reader.readU32LE().status.error == Error::NeedData);
    CHECK(reader.streamPosition() == 0);

    reader.feedZeroCopy(
        std::span<const std::byte>(stream.data() + 2, stream.size() - 2));
    auto value = reader.readU32LE();
    CHECK(value.ok());
    CHECK(value.value == 0xDEADBEEFU);
    CHECK(reader.streamPosition() == 4);
}

void test_integer_reads_across_segment_boundaries() {
    std::vector<std::byte> stream;
    appendU32LE(stream, 0x01020304U);
    appendU32LE(stream, 0x05060708U);
    appendU32LE(stream, 0x11223344U);
    appendU32LE(stream, 0x55667788U);

    StreamReader reader;
    for (std::size_t i = 0; i < stream.size(); ++i) {
        reader.feedZeroCopy(std::span<const std::byte>(stream.data() + i, 1));
    }

    auto le = reader.readU64LE();
    CHECK(le.ok());
    CHECK(le.value == 0x0506070801020304ULL);

    auto be = reader.readU64BE();
    CHECK(be.ok());
    CHECK(be.value == 0x4433221188776655ULL);

    CHECK(reader.bufferedBytes() == 0);
}

void test_feed_copy_outlives_source_buffer() {
    StreamReader reader;
    {
        std::vector<std::byte> scratch;
        appendU32LE(scratch, 0xAABBCCDDU);
        reader.feedCopy(scratch.data(), scratch.size());
    }
    auto value = reader.readU32LE();
    CHECK(value.ok());
    CHECK(value.value == 0xAABBCCDDU);
}

void test_discard_remainder() {
    std::vector<std::byte> child =
        makeLeaf(chunkio::fourCc('c', 'h', 'l', 'd'), makePayload(8, 3));
    std::vector<std::byte> list =
        makeList(chunkio::fourCc('L', '0', '0', '3'), child);

    StreamReader reader;
    reader.feedZeroCopy(std::span<const std::byte>(list));
    auto outer = reader.readChunkHeader();
    CHECK(outer.ok());
    const bool odd = (outer.value.payload_size & 1U) == 1U;
    CHECK(reader.beginContainer(outer.value.payload_size, odd).ok());
    CHECK(reader.readU32LE().ok());
    CHECK(reader.discardContainerRemainder().ok());
    CHECK(reader.containerDepth() == 1);
    CHECK(reader.endContainer().ok());
    CHECK(reader.containerDepth() == 0);
}

struct Node {
    std::uint32_t id = 0;
    bool is_list = false;
    std::uint32_t list_type = 0;
    std::vector<std::byte> payload;
    std::vector<Node> children;
};

template <typename Feeder>
Status parseBody(StreamReader& reader, std::vector<Node>& out, Feeder& feeder) {
    while (reader.containerRemaining() > 0U) {
        auto header = reader.readChunkHeader();
        while (header.status.error == Error::NeedData && feeder()) {
            header = reader.readChunkHeader();
        }
        if (!header.ok()) {
            return header.status;
        }
        Node node;
        node.id = header.value.id;
        const bool odd = (header.value.payload_size & 1U) == 1U;

        if (header.value.id == chunkio::fourCc('L', 'I', 'S', 'T')) {
            node.is_list = true;
            Status opened =
                reader.beginContainer(header.value.payload_size, odd);
            if (!opened.ok()) {
                return opened;
            }
            auto type = reader.readU32LE();
            while (type.status.error == Error::NeedData && feeder()) {
                type = reader.readU32LE();
            }
            if (!type.ok()) {
                return type.status;
            }
            node.list_type = type.value;
            Status parsed = parseBody(reader, node.children, feeder);
            if (!parsed.ok()) {
                return parsed;
            }
            Status closed = reader.endContainer();
            if (!closed.ok()) {
                return closed;
            }
            if (odd) {
                Status aligned = reader.alignEven();
                while (aligned.error == Error::NeedData && feeder()) {
                    aligned = reader.alignEven();
                }
                if (!aligned.ok()) {
                    return aligned;
                }
            }
        } else {
            auto payload = reader.readBytes(
                static_cast<std::size_t>(header.value.payload_size));
            while (payload.status.error == Error::NeedData && feeder()) {
                payload = reader.readBytes(
                    static_cast<std::size_t>(header.value.payload_size));
            }
            if (!payload.ok()) {
                return payload.status;
            }
            node.payload = std::move(payload.value);
            if (odd) {
                Status aligned = reader.alignEven();
                while (aligned.error == Error::NeedData && feeder()) {
                    aligned = reader.alignEven();
                }
                if (!aligned.ok()) {
                    return aligned;
                }
            }
        }
        out.push_back(std::move(node));
    }
    return Status{Error::None, reader.streamPosition()};
}

std::uint64_t hashNodes(const std::vector<Node>& nodes) {
    std::uint64_t hash = 1469598103934665603ULL;
    auto mix = [&](std::uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ULL;
    };
    for (const Node& node : nodes) {
        mix(node.id);
        mix(node.is_list ? 1U : 0U);
        mix(node.list_type);
        mix(node.payload.size());
        for (std::byte b : node.payload) {
            mix(static_cast<std::uint64_t>(static_cast<std::uint8_t>(b)));
        }
        mix(hashNodes(node.children));
    }
    return hash;
}

std::vector<std::byte> buildSampleTree() {
    std::vector<std::byte> level2;
    appendLeaf(level2, chunkio::fourCc('l', '2', 'a', ' '),
               makePayload(5, 31));
    appendLeaf(level2, chunkio::fourCc('l', '2', 'b', ' '),
               makePayload(2, 41));

    std::vector<std::byte> level1;
    appendLeaf(level1, chunkio::fourCc('l', '1', 'a', ' '),
               makePayload(7, 11));
    const std::vector<std::byte> nested =
        makeList(chunkio::fourCc('I', 'D', '2', ' '), level2);
    level1.insert(level1.end(), nested.begin(), nested.end());

    std::vector<std::byte> root_body;
    appendLeaf(root_body, chunkio::fourCc('h', 'e', 'a', 'd'),
               makePayload(9, 1));
    const std::vector<std::byte> list1 =
        makeList(chunkio::fourCc('I', 'D', '1', ' '), level1);
    root_body.insert(root_body.end(), list1.begin(), list1.end());
    appendLeaf(root_body, chunkio::fourCc('t', 'a', 'i', 'l'),
               makePayload(1, 99));

    return makeList(chunkio::fourCc('R', 'I', 'F', 'F'), root_body);
}

void test_end_to_end_parser_under_all_feed_splits() {
    const std::vector<std::byte> tree = buildSampleTree();

    std::uint64_t reference = 0;
    {
        StreamReader reader;
        reader.feedZeroCopy(std::span<const std::byte>(tree));
        auto root = reader.readChunkHeader();
        CHECK(root.ok());
        const bool odd = (root.value.payload_size & 1U) == 1U;
        CHECK(reader.beginContainer(root.value.payload_size, odd).ok());
        CHECK(reader.readU32LE().ok());
        std::vector<Node> nodes;
        auto no_feed = [] { return false; };
        CHECK(parseBody(reader, nodes, no_feed).ok());
        CHECK(reader.endContainerAligned().ok());
        reference = hashNodes(nodes);
        CHECK(reference != 0);
    }

    const std::size_t splits[] = {1, 2, 3, 5, 8, 13, 64, tree.size()};
    for (std::size_t split : splits) {
        StreamReader reader;
        Pump pump(reader, tree, split);
        auto root =
            pump.run([](StreamReader& r) { return r.readChunkHeader(); });
        CHECK(root.ok());
        const bool odd = (root.value.payload_size & 1U) == 1U;
        CHECK(reader.beginContainer(root.value.payload_size, odd).ok());
        CHECK(pump.run([](StreamReader& r) { return r.readU32LE(); }).ok());
        std::vector<Node> nodes;
        std::size_t pump_fed = pump.fedBytes();
        auto feeder = [&] {
            if (pump_fed >= tree.size()) {
                return false;
            }
            const std::size_t n = std::min(split, tree.size() - pump_fed);
            reader.feedZeroCopy(
                std::span<const std::byte>(tree.data() + pump_fed, n));
            pump_fed += n;
            return true;
        };
        CHECK(parseBody(reader, nodes, feeder).ok());
        CHECK(reader.endContainerAligned().ok());
        CHECK(hashNodes(nodes) == reference);
        CHECK(reader.bufferedBytes() == 0);
    }
}

class Xorshift64 {
public:
    explicit Xorshift64(std::uint64_t seed) : state_(seed) {}

    std::uint64_t next() {
        std::uint64_t x = state_;
        x ^= x << 13U;
        x ^= x >> 7U;
        x ^= x << 17U;
        state_ = x;
        return x;
    }

    std::size_t bounded(std::size_t limit) {
        return static_cast<std::size_t>(next() % limit);
    }

private:
    std::uint64_t state_;
};

void fuzzParse(const std::vector<std::byte>& bytes) {
    StreamReader reader(8);
    std::size_t cursor = 0;
    auto feed_more = [&]() -> bool {
        if (cursor >= bytes.size()) {
            return false;
        }
        const std::size_t chunk =
            1U + static_cast<std::size_t>(
                     static_cast<std::uint8_t>(bytes[cursor])) %
                     16U;
        const std::size_t n = std::min(chunk, bytes.size() - cursor);
        reader.feedZeroCopy(
            std::span<const std::byte>(bytes.data() + cursor, n));
        cursor += n;
        return true;
    };

    while (true) {
        auto header = reader.readChunkHeader();
        while (header.status.error == Error::NeedData && feed_more()) {
            header = reader.readChunkHeader();
        }
        if (!header.ok()) {
            return;
        }
        const bool odd = (header.value.payload_size & 1U) == 1U;

        if (header.value.id == chunkio::fourCc('L', 'I', 'S', 'T')) {
            Status opened =
                reader.beginContainer(header.value.payload_size, odd);
            if (!opened.ok()) {
                return;
            }
            auto type = reader.readU32LE();
            while (type.status.error == Error::NeedData && feed_more()) {
                type = reader.readU32LE();
            }
            if (!type.ok()) {
                return;
            }
            continue;
        }

        Status skipped = reader.skip(header.value.payload_size);
        while (skipped.error == Error::NeedData && feed_more()) {
            skipped = reader.skip(header.value.payload_size);
        }
        if (!skipped.ok()) {
            return;
        }
        if (odd) {
            Status aligned = reader.alignEven(false);
            while (aligned.error == Error::NeedData && feed_more()) {
                aligned = reader.alignEven(false);
            }
            if (!aligned.ok()) {
                return;
            }
        }
        while (reader.containerDepth() > 0U &&
               reader.containerRemaining() == 0U) {
            Status closed = reader.endContainerAligned(false);
            if (!closed.ok()) {
                return;
            }
        }
    }
}

void test_fuzz_never_reads_out_of_bounds() {
    const std::vector<std::byte> tree = buildSampleTree();
    Xorshift64 rng(0x123456789ABCDEF0ULL);

    for (int iteration = 0; iteration < 400; ++iteration) {
        std::vector<std::byte> mutated = tree;
        const std::size_t mutations = 1U + rng.bounded(4U);
        for (std::size_t m = 0; m < mutations; ++m) {
            const std::size_t pos = rng.bounded(mutated.size());
            const std::uint8_t mode =
                static_cast<std::uint8_t>(rng.bounded(3U));
            if (mode == 0U) {
                mutated[pos] =
                    static_cast<std::byte>(rng.next() & 0xFFU);
            } else if (mode == 1U && pos + 4U <= mutated.size()) {
                const std::uint32_t value =
                    static_cast<std::uint32_t>(rng.next());
                for (unsigned k = 0; k < 4U; ++k) {
                    const auto shift = 8U * k;
                    mutated[pos + static_cast<std::size_t>(k)] =
                        static_cast<std::byte>((value >> shift) & 0xFFU);
                }
            } else if (!mutated.empty()) {
                mutated.resize(1U + rng.bounded(mutated.size()));
            }
        }
        fuzzParse(mutated);
    }

    for (int iteration = 0; iteration < 200; ++iteration) {
        std::vector<std::byte> garbage(1U + rng.bounded(128U));
        for (std::byte& b : garbage) {
            b = static_cast<std::byte>(rng.next() & 0xFFU);
        }
        fuzzParse(garbage);
    }
}

}  // namespace

int main() {
    test_odd_payload_alignment();
    test_misaligned_header_without_skip();
    test_invalid_padding_byte();
    test_child_cannot_cross_parent_boundary();
    test_unclosed_container_rejected();
    test_depth_limit();
    test_huge_and_wrapping_sizes_are_rejected();
    test_need_data_is_stateless_and_retryable();
    test_integer_reads_across_segment_boundaries();
    test_feed_copy_outlives_source_buffer();
    test_discard_remainder();
    test_end_to_end_parser_under_all_feed_splits();
    test_fuzz_never_reads_out_of_bounds();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all chunkio tests passed\n");
    return 0;
}
