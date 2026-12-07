#include <clay/clay.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error(message);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

std::string describe(const clay::ClayCode& codec) {
    std::ostringstream out;
    out << "(k=" << codec.k() << ",m=" << codec.m() << ",d=" << codec.d()
        << ",q=" << codec.q() << ",t=" << codec.t()
        << ",alpha=" << codec.alpha() << ")";
    return out.str();
}

clay::Chunks make_data(const clay::ClayCode& codec, std::size_t lane_width,
                       std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> dist(0, 255);
    clay::Chunks data(
        static_cast<std::size_t>(codec.k()),
        clay::Chunk(codec.alpha() * lane_width));
    for (auto& chunk : data) {
        for (auto& value : chunk) {
            value = static_cast<clay::Byte>(dist(rng));
        }
    }
    return data;
}

bool same(const clay::Chunk& a, const clay::Chunk& b) {
    return a == b;
}

void test_gf_and_transforms() {
    const clay::detail::GF256& gf = clay::detail::GF256::instance();
    for (int value = 1; value < 256; ++value) {
        const clay::Byte a = static_cast<clay::Byte>(value);
        require(clay::gf_mul(a, clay::gf_inv(a)) == 1,
                "GF inverse identity failed");
        require(clay::gf_mul(a, 1) == a, "GF multiplication identity failed");
        require(clay::gf_add(a, a) == 0, "GF characteristic-two addition failed");
    }
    require(gf.exp[0] == 1 && gf.exp[1] == 2, "GF tables are invalid");

    for (const clay::Config config :
         {clay::Config(4, 2, 5), clay::Config(5, 3, 7),
          clay::Config(8, 4, 11)}) {
        clay::ClayCode codec(config);
        std::mt19937 rng(static_cast<std::uint32_t>(config.alpha()));
        std::uniform_int_distribution<int> dist(0, 255);
        clay::Chunks arbitrary(
            static_cast<std::size_t>(codec.n()),
            clay::Chunk(codec.alpha() * 3));
        for (auto& chunk : arbitrary) {
            for (auto& value : chunk) {
                value = static_cast<clay::Byte>(dist(rng));
            }
        }
        const clay::Chunks coupled = codec.pft(arbitrary);
        const clay::Chunks uncoupled = codec.prt(coupled);
        for (int node = 0; node < codec.n(); ++node) {
            require(same(arbitrary[static_cast<std::size_t>(node)],
                         uncoupled[static_cast<std::size_t>(node)]),
                    "PRT(PFT(U)) failed for " + describe(codec));
        }
    }
}

void test_round_trip(const clay::Config& config, std::size_t lane_width,
                     std::uint32_t seed) {
    clay::ClayCode codec(config);
    const clay::Chunks data = make_data(codec, lane_width, seed);
    const clay::Chunks encoded = codec.encode(data);
    require(encoded.size() == static_cast<std::size_t>(codec.n()),
            "encode returned the wrong number of chunks");

    const clay::Chunks recovered = codec.decode(encoded);
    require(recovered.size() == static_cast<std::size_t>(codec.k()),
            "decode returned the wrong number of data chunks");
    for (int node = 0; node < codec.k(); ++node) {
        require(same(data[static_cast<std::size_t>(node)],
                     recovered[static_cast<std::size_t>(node)]),
                "encode/decode round trip failed for " + describe(codec));
    }

    const clay::Chunk flat = codec.decode_data(encoded);
    clay::Chunk expected_flat;
    for (const auto& chunk : data) {
        expected_flat.insert(expected_flat.end(), chunk.begin(), chunk.end());
    }
    require(flat == expected_flat,
            "flat decode round trip failed for " + describe(codec));
}

void test_single_repair(const clay::Config& config, std::size_t lane_width,
                        std::uint32_t seed) {
    clay::ClayCode codec(config);
    const clay::Chunks data = make_data(codec, lane_width, seed);
    const clay::Chunks encoded = codec.encode(data);

    for (int failed = 0; failed < codec.n(); ++failed) {
        if (!codec.supports_optimal_repair(failed)) {
            bool rejected = false;
            try {
                std::vector<int> alive;
                for (int node = 0; node < codec.n(); ++node) {
                    if (node != failed) {
                        alive.push_back(node);
                    }
                }
                (void)codec.plan_single_repair(
                    failed, codec.choose_helpers(failed, alive));
            } catch (const clay::Error&) {
                rejected = true;
            }
            require(rejected,
                    "virtual-slot repair was not rejected for " +
                        describe(codec));
            continue;
        }
        std::vector<int> alive;
        for (int node = 0; node < codec.n(); ++node) {
            if (node != failed) {
                alive.push_back(node);
            }
        }
        const std::vector<int> helpers =
            codec.choose_helpers(failed, alive);
        require(static_cast<int>(helpers.size()) == codec.d(),
                "helper selection returned the wrong count");
        const clay::RepairPlan plan =
            codec.plan_single_repair(failed, helpers);
        require(plan.total_subpackets() ==
                    static_cast<std::size_t>(codec.d()) * codec.beta(),
                "repair plan is not d * beta sub-packets");
        require(plan.reads.size() ==
                    static_cast<std::size_t>(codec.d()) * codec.beta(),
                "repair plan cardinality mismatch");
        require(plan.dimension == codec.node_y(failed),
                "repair dimension mismatch");
        require(plan.coordinate == codec.node_x(failed),
                "repair coordinate mismatch");

        std::map<int, std::size_t> per_helper;
        for (const clay::ReadRequest& request : plan.reads) {
            require(codec.digit(request.subpacket, plan.dimension) ==
                        static_cast<std::size_t>(plan.coordinate),
                    "repair read is not aligned with the failed dimension");
            ++per_helper[request.node];
        }
        require(static_cast<int>(per_helper.size()) == codec.d(),
                "repair plan does not cover exactly d helpers");
        for (const auto& entry : per_helper) {
            require(entry.second == codec.beta(),
                    "helper did not contribute exactly alpha/q sub-packets");
        }

        std::vector<bool> read(static_cast<std::size_t>(codec.n()) *
                                   codec.alpha(),
                               false);
        std::size_t reader_calls = 0;
        std::size_t bytes_read = 0;
        const clay::Chunk repaired = codec.repair(
            plan, [&](int node, std::size_t subpacket) {
                ++reader_calls;
                const std::size_t width = encoded[static_cast<std::size_t>(node)]
                                              .size() /
                                          codec.alpha();
                bytes_read += width;
                const std::size_t index =
                    static_cast<std::size_t>(node) * codec.alpha() + subpacket;
                require(!read[index], "repair read the same sub-packet twice");
                read[index] = true;
                const clay::Chunk& chunk =
                    encoded[static_cast<std::size_t>(node)];
                return clay::Chunk(
                    chunk.begin() + static_cast<std::ptrdiff_t>(
                                        subpacket * width),
                    chunk.begin() + static_cast<std::ptrdiff_t>(
                                        (subpacket + 1) * width));
            });

        require(reader_calls ==
                    static_cast<std::size_t>(codec.d()) * codec.beta(),
                "reader was called outside the partial-read plan");
        require(bytes_read == static_cast<std::size_t>(codec.d()) *
                                  codec.beta() * lane_width,
                "repair read the wrong number of sub-packet bytes");
        require(same(repaired, encoded[static_cast<std::size_t>(failed)]),
                "single-node repair did not restore the failed chunk for " +
                    describe(codec));
    }
}

void test_multi_erasure(const clay::Config& config, std::size_t lane_width,
                        std::uint32_t seed) {
    clay::ClayCode codec(config);
    const clay::Chunks data = make_data(codec, lane_width, seed);
    const clay::Chunks encoded = codec.encode(data);

    std::vector<int> erased;
    for (int i = 0; i < codec.m(); ++i) {
        erased.push_back((i * 3 + 1) % codec.n());
    }
    clay::Chunks damaged = encoded;
    for (int node : erased) {
        damaged[static_cast<std::size_t>(node)] = clay::Chunk{};
    }
    const clay::Chunks recovered = codec.decode_all(damaged);
    require(recovered.size() == static_cast<std::size_t>(codec.n()),
            "decode_all returned the wrong number of chunks");
    for (int node = 0; node < codec.n(); ++node) {
        require(same(recovered[static_cast<std::size_t>(node)],
                     encoded[static_cast<std::size_t>(node)]),
                "multi-node erasure recovery failed for node " +
                    std::to_string(node) + " in " + describe(codec));
    }

    const clay::Chunks recovered_data = codec.decode(damaged);
    for (int node = 0; node < codec.k(); ++node) {
        require(same(recovered_data[static_cast<std::size_t>(node)],
                     data[static_cast<std::size_t>(node)]),
                "multi-node data recovery failed for " + describe(codec));
    }
}

void test_invalid_parameters() {
    auto expect_error = [](const clay::Config& config) {
        try {
            clay::ClayCode codec(config);
        } catch (const clay::Error&) {
            return;
        }
        fail("invalid parameter set was accepted");
    };
    expect_error(clay::Config(4, 1, 4));
    expect_error(clay::Config(4, 2, 3));
    expect_error(clay::Config(4, 2, 6));
    expect_error(clay::Config(0, 2, 1));
}

}  // namespace

int main() {
    try {
        test_gf_and_transforms();

        const std::array<clay::Config, 12> cases = {
            clay::Config(2, 2, 3),
            clay::Config(4, 2, 5), clay::Config(4, 2, 4),
            clay::Config(5, 3, 7), clay::Config(6, 3, 8),
            clay::Config(7, 3, 8), clay::Config(8, 4, 11),
            clay::Config(4, 3, 5), clay::Config(5, 2, 6),
            clay::Config(9, 2, 9), clay::Config(5, 3, 6),
            clay::Config(8, 4, 10)};

        for (std::size_t i = 0; i < cases.size(); ++i) {
            const std::size_t lane_width = (i == 5) ? 1 : 2;
            test_round_trip(cases[i], lane_width,
                            static_cast<std::uint32_t>(100 + i));
            test_single_repair(cases[i], lane_width,
                               static_cast<std::uint32_t>(200 + i));
            test_multi_erasure(cases[i], lane_width,
                               static_cast<std::uint32_t>(300 + i));
        }
        test_invalid_parameters();
        std::cout << "all CLAY codec tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "test failure: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
