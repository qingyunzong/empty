#ifndef CLAY_CLAY_HPP
#define CLAY_CLAY_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace clay {

using Byte = std::uint8_t;
using Chunk = std::vector<Byte>;
using Chunks = std::vector<Chunk>;

class Error : public std::runtime_error {
public:
    explicit Error(const std::string& message) : std::runtime_error(message) {}
};

struct Config {
    int k = 0;
    int m = 0;
    int d = 0;

    Config() = default;
    Config(int data_blocks, int parity_blocks, int helper_nodes)
        : k(data_blocks), m(parity_blocks), d(helper_nodes) {}
    Config(int data_blocks, int parity_blocks)
        : k(data_blocks), m(parity_blocks), d(data_blocks + parity_blocks - 1) {}

    int n() const { return k + m; }
    int q() const { return d - k + 1; }
    int t() const { return (n() + q() - 1) / q(); }

    std::size_t alpha() const {
        std::size_t result = 1;
        for (int layer = 0; layer < t(); ++layer) {
            if (result >
                std::numeric_limits<std::size_t>::max() /
                    static_cast<std::size_t>(q())) {
                throw Error("sub-packetization level overflows size_t");
            }
            result *= static_cast<std::size_t>(q());
        }
        return result;
    }

    std::size_t beta() const { return alpha() / static_cast<std::size_t>(q()); }
};

namespace detail {

// GF(2^8), primitive polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11d).
struct GF256 {
    std::array<std::uint16_t, 512> exp{};
    std::array<std::uint8_t, 256> log{};

    GF256() {
        std::uint16_t value = 1;
        for (int i = 0; i < 255; ++i) {
            exp[static_cast<std::size_t>(i)] = value;
            log[value] = static_cast<std::uint8_t>(i);
            value = static_cast<std::uint16_t>(value << 1);
            if ((value & 0x100u) != 0u) {
                value ^= 0x11Du;
            }
        }
        for (int i = 255; i < 512; ++i) {
            exp[static_cast<std::size_t>(i)] =
                exp[static_cast<std::size_t>(i - 255)];
        }
    }

    static const GF256& instance() {
        static const GF256 tables;
        return tables;
    }

    static Byte add(Byte a, Byte b) { return static_cast<Byte>(a ^ b); }
    static Byte sub(Byte a, Byte b) { return static_cast<Byte>(a ^ b); }

    static Byte mul(Byte a, Byte b) {
        if (a == 0 || b == 0) {
            return 0;
        }
        const GF256& gf = instance();
        return static_cast<Byte>(
            gf.exp[static_cast<std::size_t>(gf.log[a]) + gf.log[b]]);
    }

    static Byte inv(Byte a) {
        if (a == 0) {
            throw Error("cannot invert zero in GF(2^8)");
        }
        const GF256& gf = instance();
        return static_cast<Byte>(
            gf.exp[255u - static_cast<unsigned>(gf.log[a])]);
    }

    static Byte div(Byte a, Byte b) {
        if (b == 0) {
            throw Error("division by zero in GF(2^8)");
        }
        return a == 0 ? 0 : mul(a, inv(b));
    }

    static Byte pow(Byte base, std::size_t exponent) {
        if (exponent == 0) {
            return 1;
        }
        if (base == 0) {
            return 0;
        }
        const GF256& gf = instance();
        const std::uint32_t scaled =
            static_cast<std::uint32_t>(gf.log[base]) *
            static_cast<std::uint32_t>(exponent % 255u);
        return static_cast<Byte>(gf.exp[scaled % 255u]);
    }
};

struct Matrix {
    std::size_t rows = 0;
    std::size_t cols = 0;
    std::vector<Byte> values;

    Matrix() = default;
    Matrix(std::size_t row_count, std::size_t col_count)
        : rows(row_count),
          cols(col_count),
          values(row_count * col_count, static_cast<Byte>(0)) {}

    Byte& at(std::size_t row, std::size_t col) {
        return values[row * cols + col];
    }
    Byte at(std::size_t row, std::size_t col) const {
        return values[row * cols + col];
    }
};

inline Matrix mat_mul(const Matrix& a, const Matrix& b) {
    if (a.cols != b.rows) {
        throw Error("matrix dimensions do not match");
    }
    Matrix out(a.rows, b.cols);
    for (std::size_t i = 0; i < a.rows; ++i) {
        for (std::size_t k = 0; k < a.cols; ++k) {
            const Byte coeff = a.at(i, k);
            if (coeff == 0) {
                continue;
            }
            for (std::size_t j = 0; j < b.cols; ++j) {
                out.at(i, j) = GF256::add(
                    out.at(i, j), GF256::mul(coeff, b.at(k, j)));
            }
        }
    }
    return out;
}

inline bool invert(const Matrix& input, Matrix& inverse) {
    if (input.rows != input.cols) {
        return false;
    }
    const std::size_t n = input.rows;
    Matrix work = input;
    inverse = Matrix(n, n);
    for (std::size_t i = 0; i < n; ++i) {
        inverse.at(i, i) = 1;
    }
    const GF256& gf = GF256::instance();
    for (std::size_t col = 0; col < n; ++col) {
        std::size_t pivot = col;
        while (pivot < n && work.at(pivot, col) == 0) {
            ++pivot;
        }
        if (pivot == n) {
            return false;
        }
        if (pivot != col) {
            for (std::size_t j = 0; j < n; ++j) {
                std::swap(work.at(col, j), work.at(pivot, j));
                std::swap(inverse.at(col, j), inverse.at(pivot, j));
            }
        }
        const Byte scale = gf.inv(work.at(col, col));
        if (scale != 1) {
            for (std::size_t j = 0; j < n; ++j) {
                work.at(col, j) = GF256::mul(work.at(col, j), scale);
                inverse.at(col, j) = GF256::mul(inverse.at(col, j), scale);
            }
        }
        for (std::size_t row = 0; row < n; ++row) {
            if (row == col) {
                continue;
            }
            const Byte factor = work.at(row, col);
            if (factor == 0) {
                continue;
            }
            for (std::size_t j = 0; j < n; ++j) {
                work.at(row, j) = GF256::add(
                    work.at(row, j), GF256::mul(factor, work.at(col, j)));
                inverse.at(row, j) = GF256::add(
                    inverse.at(row, j),
                    GF256::mul(factor, inverse.at(col, j)));
            }
        }
    }
    return true;
}

inline std::size_t checked_power(std::size_t base, int exponent) {
    std::size_t result = 1;
    for (int i = 0; i < exponent; ++i) {
        if (base != 0 &&
            result > std::numeric_limits<std::size_t>::max() / base) {
            throw Error("sub-packetization level overflows size_t");
        }
        result *= base;
    }
    return result;
}

}  // namespace detail

struct ReadRequest {
    int node = 0;
    std::size_t subpacket = 0;
};

struct RepairPlan {
    int failed_node = -1;
    int dimension = 0;
    int coordinate = 0;
    std::size_t subpackets_per_helper = 0;
    std::vector<ReadRequest> reads;

    std::size_t total_subpackets() const { return reads.size(); }
};

class ClayCode {
public:
    using SubpacketReader =
        std::function<Chunk(int node, std::size_t subpacket)>;

    explicit ClayCode(const Config& config) : config_(config) {
        validate();
        build_mds_generator();
    }

    ClayCode(int k, int m, int d) : ClayCode(Config(k, m, d)) {}
    ClayCode(int k, int m) : ClayCode(Config(k, m)) {}

    const Config& config() const { return config_; }
    int k() const { return config_.k; }
    int m() const { return config_.m; }
    int d() const { return config_.d; }
    int n() const { return config_.n(); }
    int q() const { return config_.q(); }
    int t() const { return config_.t(); }
    std::size_t alpha() const { return config_.alpha(); }
    std::size_t beta() const { return config_.beta(); }
    int data_blocks() const { return k(); }
    int parity_blocks() const { return m(); }
    int helper_nodes() const { return d(); }
    int total_nodes() const { return n(); }
    std::size_t subpacketization() const { return alpha(); }
    std::size_t repair_subpackets() const { return beta(); }

    // Encodes k equal-size data chunks. Each chunk length must be a multiple of
    // alpha; one alpha-sized slice is one sub-packet. The returned vector has
    // n stored chunks. Data nodes occupy positions 0..k-1 in the uncoupled
    // codeword, but the stored chunks are coupled and are therefore not
    // byte-identical to the inputs.
    Chunks encode(const Chunks& data_chunks) const {
        if (static_cast<int>(data_chunks.size()) != k()) {
            throw Error("encode requires exactly k data chunks");
        }
        const std::size_t chunk_width = common_width(data_chunks);
        if (chunk_width % alpha() != 0) {
            throw Error("data chunk size must be divisible by alpha");
        }
        const std::size_t width = chunk_width / alpha();
        for (const auto& chunk : data_chunks) {
            if (chunk.size() != chunk_width) {
                throw Error("data chunks must have equal size divisible by alpha");
            }
        }

        Chunks encoded(static_cast<std::size_t>(n()), Chunk(chunk_width));
        if (chunk_width == 0) {
            return encoded;
        }

        // The byte-wide transform is linear. Apply the same PFT to every
        // sub-packet byte lane.
        for (std::size_t lane = 0; lane < width; ++lane) {
            std::vector<Byte> layers(static_cast<std::size_t>(n()) * alpha());
            for (std::size_t z = 0; z < alpha(); ++z) {
                for (int node = 0; node < n(); ++node) {
                    Byte value = 0;
                    for (int data_node = 0; data_node < k(); ++data_node) {
                        value = detail::GF256::add(
                            value,
                            detail::GF256::mul(
                                mds_.at(static_cast<std::size_t>(node),
                                        static_cast<std::size_t>(data_node)),
                                data_chunks[static_cast<std::size_t>(data_node)]
                                           [z * width + lane]));
                    }
                    layers[static_cast<std::size_t>(node) * alpha() + z] =
                        value;
                }
            }
            apply_pft(layers);
            for (int node = 0; node < n(); ++node) {
                for (std::size_t z = 0; z < alpha(); ++z) {
                    encoded[static_cast<std::size_t>(node)]
                           [z * width + lane] =
                        layers[static_cast<std::size_t>(node) * alpha() + z];
                }
            }
        }
        return encoded;
    }

    // Convenience overload for flat inputs. The input is exactly k chunks,
    // each chunk_size bytes, and chunk_size must be divisible by alpha.
    Chunks encode(const Chunk& flat_data, std::size_t chunk_size) const {
        if (chunk_size == 0 || chunk_size % alpha() != 0) {
            throw Error("chunk_size must be nonzero and divisible by alpha");
        }
        if (flat_data.size() !=
            static_cast<std::size_t>(k()) * chunk_size) {
            throw Error("flat input size must equal k * chunk_size");
        }
        Chunks chunks(static_cast<std::size_t>(k()), Chunk(chunk_size));
        for (int node = 0; node < k(); ++node) {
            std::copy(
                flat_data.begin() +
                    static_cast<std::ptrdiff_t>(node) *
                        static_cast<std::ptrdiff_t>(chunk_size),
                flat_data.begin() +
                    static_cast<std::ptrdiff_t>(node + 1) *
                        static_cast<std::ptrdiff_t>(chunk_size),
                chunks[static_cast<std::size_t>(node)].begin());
        }
        return encode(chunks);
    }

    // Decodes up to m full-node erasures and returns all n chunks. Missing
    // chunks are represented by empty vectors in the input.
    Chunks decode_all(const Chunks& stored_chunks) const {
        if (stored_chunks.size() != static_cast<std::size_t>(n())) {
            throw Error("decode_all requires n chunk slots");
        }
        std::vector<int> missing;
        std::vector<int> survivors;
        std::size_t width = 0;
        for (int node = 0; node < n(); ++node) {
            const Chunk& chunk = stored_chunks[static_cast<std::size_t>(node)];
            if (chunk.empty()) {
                missing.push_back(node);
            } else {
                survivors.push_back(node);
                if (width == 0) {
                    width = chunk.size();
                } else if (chunk.size() != width) {
                    throw Error("stored chunks must have equal size");
                }
            }
        }
        if (static_cast<int>(missing.size()) > m()) {
            throw Error("number of missing nodes exceeds m");
        }
        if (missing.empty()) {
            return stored_chunks;
        }
        if (static_cast<int>(survivors.size()) < k()) {
            throw Error("fewer than k surviving nodes");
        }
        if (width % alpha() != 0) {
            throw Error("chunk size must be divisible by alpha");
        }
        const std::size_t lane_width = width / alpha();

        std::vector<ReadRequest> observations;
        observations.reserve(survivors.size() * alpha());
        for (int node : survivors) {
            for (std::size_t z = 0; z < alpha(); ++z) {
                observations.push_back(ReadRequest{node, z});
            }
        }
        std::vector<ReadRequest> targets;
        targets.reserve(missing.size() * alpha());
        for (int node : missing) {
            for (std::size_t z = 0; z < alpha(); ++z) {
                targets.push_back(ReadRequest{node, z});
            }
        }

        const detail::Matrix coefficients =
            solve_codeword_map(observations, targets);

        std::vector<Chunk> observed_values;
        observed_values.reserve(observations.size());
        for (const ReadRequest& request : observations) {
            const Chunk& chunk =
                stored_chunks[static_cast<std::size_t>(request.node)];
            const auto begin = chunk.begin() + static_cast<std::ptrdiff_t>(
                                                 request.subpacket * lane_width);
            observed_values.emplace_back(
                begin, begin + static_cast<std::ptrdiff_t>(lane_width));
        }

        Chunks result = stored_chunks;
        std::vector<Chunk> recovered(targets.size(),
                                     Chunk(lane_width, static_cast<Byte>(0)));
        for (std::size_t target = 0; target < targets.size(); ++target) {
            for (std::size_t source = 0; source < observations.size(); ++source) {
                const Byte coeff = coefficients.at(target, source);
                if (coeff == 0) {
                    continue;
                }
                const Chunk& value = observed_values[source];
                Chunk& out = recovered[target];
                for (std::size_t lane = 0; lane < lane_width; ++lane) {
                    out[lane] = detail::GF256::add(
                        out[lane],
                        detail::GF256::mul(coeff, value[lane]));
                }
            }
        }
        for (std::size_t i = 0; i < targets.size(); ++i) {
            const ReadRequest& request = targets[i];
            Chunk& chunk = result[static_cast<std::size_t>(request.node)];
            if (chunk.empty()) {
                chunk.resize(width, static_cast<Byte>(0));
            }
            std::copy(
                recovered[i].begin(), recovered[i].end(),
                chunk.begin() +
                    static_cast<std::ptrdiff_t>(request.subpacket * lane_width));
        }
        return result;
    }

    // Decodes the original k data chunks from a (possibly damaged) codeword.
    Chunks decode(const Chunks& stored_chunks) const {
        Chunks all = decode_all(stored_chunks);
        if (all.empty()) {
            return Chunks();
        }
        const std::size_t width = all.front().size();
        if (width % alpha() != 0) {
            throw Error("chunk size must be divisible by alpha");
        }
        const std::size_t lane_width = width / alpha();
        Chunks data(static_cast<std::size_t>(k()), Chunk(width));

        std::vector<Byte> layers(static_cast<std::size_t>(n()) * alpha());
        for (std::size_t lane = 0; lane < lane_width; ++lane) {
            for (int node = 0; node < n(); ++node) {
                for (std::size_t z = 0; z < alpha(); ++z) {
                    layers[static_cast<std::size_t>(node) * alpha() + z] =
                        all[static_cast<std::size_t>(node)]
                           [z * lane_width + lane];
                }
            }
            apply_prt(layers);
            for (int node = 0; node < k(); ++node) {
                for (std::size_t z = 0; z < alpha(); ++z) {
                    data[static_cast<std::size_t>(node)]
                        [z * lane_width + lane] =
                        layers[static_cast<std::size_t>(node) * alpha() + z];
                }
            }
        }
        return data;
    }

    // Flattened variant: returns exactly k * chunk_size original data bytes.
    Chunk decode_data(const Chunks& stored_chunks) const {
        Chunks data = decode(stored_chunks);
        Chunk flat;
        if (data.empty()) {
            return flat;
        }
        flat.reserve(data.size() * data.front().size());
        for (const Chunk& chunk : data) {
            flat.insert(flat.end(), chunk.begin(), chunk.end());
        }
        return flat;
    }

    Chunks decode(
        const std::vector<std::optional<Chunk>>& stored_chunks) const {
        Chunks chunks(static_cast<std::size_t>(n()));
        if (stored_chunks.size() != chunks.size()) {
            throw Error("decode requires n optional chunk slots");
        }
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            if (stored_chunks[i].has_value()) {
                chunks[i] = *stored_chunks[i];
            }
        }
        return decode(chunks);
    }

    Chunks decode_all(
        const std::vector<std::optional<Chunk>>& stored_chunks) const {
        Chunks chunks(static_cast<std::size_t>(n()));
        if (stored_chunks.size() != chunks.size()) {
            throw Error("decode_all requires n optional chunk slots");
        }
        for (std::size_t i = 0; i < chunks.size(); ++i) {
            if (stored_chunks[i].has_value()) {
                chunks[i] = *stored_chunks[i];
            }
        }
        return decode_all(chunks);
    }

    // Exposed coupled-layer transforms. Inputs are n chunks whose length is
    // alpha * lane_width. PFT maps an uncoupled codeword U to stored C; PRT
    // maps stored C back to U. Both are byte-wise linear transforms over every
    // sub-packet byte lane.
    Chunks pairwise_forward_transform(const Chunks& uncoupled_chunks) const {
        return transform_chunks(uncoupled_chunks, true);
    }

    Chunks pairwise_reverse_transform(const Chunks& coupled_chunks) const {
        return transform_chunks(coupled_chunks, false);
    }

    Chunks pft(const Chunks& uncoupled_chunks) const {
        return pairwise_forward_transform(uncoupled_chunks);
    }

    Chunks prt(const Chunks& coupled_chunks) const {
        return pairwise_reverse_transform(coupled_chunks);
    }

    void pft_in_place(Chunks& chunks) const {
        chunks = pairwise_forward_transform(chunks);
    }

    void prt_in_place(Chunks& chunks) const {
        chunks = pairwise_reverse_transform(chunks);
    }

    // The d helpers for a single repair are chosen from alive nodes. Every
    // surviving node in the failed node's y-section is included first, as
    // required by the CLAY repair rule.
    std::vector<int> choose_helpers(int failed_node,
                                    const std::vector<int>& alive_nodes) const {
        validate_node(failed_node);
        std::vector<bool> alive(static_cast<std::size_t>(n()), false);
        for (int node : alive_nodes) {
            validate_node(node);
            alive[static_cast<std::size_t>(node)] = true;
        }
        // The alive set may describe the cluster before failure.
        alive[static_cast<std::size_t>(failed_node)] = false;

        std::vector<int> helpers;
        helpers.reserve(static_cast<std::size_t>(d()));
        const int failed_y = node_y(failed_node);
        for (int node = 0; node < n(); ++node) {
            if (alive[static_cast<std::size_t>(node)] &&
                node_y(node) == failed_y) {
                helpers.push_back(node);
            }
        }
        for (int node = 0; node < n() && static_cast<int>(helpers.size()) < d();
             ++node) {
            if (alive[static_cast<std::size_t>(node)] &&
                std::find(helpers.begin(), helpers.end(), node) ==
                    helpers.end()) {
                helpers.push_back(node);
            }
        }
        if (static_cast<int>(helpers.size()) < d()) {
            throw Error("not enough alive helper nodes");
        }
        helpers.resize(static_cast<std::size_t>(d()));
        return helpers;
    }

    RepairPlan plan_single_repair(int failed_node,
                                  const std::vector<int>& helpers) const {
        validate_helpers(failed_node, helpers);
        if (!supports_optimal_repair(failed_node)) {
            throw Error(
                "this y-section contains virtual slots; the canonical CLAY "
                "optimal-repair construction requires n to be divisible by q");
        }
        RepairPlan plan;
        plan.failed_node = failed_node;
        plan.dimension = node_y(failed_node);
        plan.coordinate = node_x(failed_node);
        plan.subpackets_per_helper = beta();
        plan.reads.reserve(static_cast<std::size_t>(d()) * beta());
        for (int helper : helpers) {
            for (std::size_t z = 0; z < alpha(); ++z) {
                if (digit(z, plan.dimension) ==
                    static_cast<std::size_t>(plan.coordinate)) {
                    plan.reads.push_back(ReadRequest{helper, z});
                }
            }
        }
        if (plan.reads.size() !=
            static_cast<std::size_t>(d()) * beta()) {
            throw Error("internal error while building repair plan");
        }
        return plan;
    }

    // A full q-node y-section has the canonical pairwise structure required by
    // the information-theoretic single-node repair. This is always true when
    // q divides n. A shortened tail section remains fully usable for encoding,
    // decoding, and multi-node recovery, but it cannot claim the canonical
    // alpha/q-per-helper repair plan.
    bool supports_optimal_repair(int failed_node) const {
        validate_node(failed_node);
        int section_size = 0;
        const int failed_y = node_y(failed_node);
        for (int node = 0; node < n(); ++node) {
            if (node_y(node) == failed_y) {
                ++section_size;
            }
        }
        return section_size == q();
    }

    // Aliases used by some storage integrations.
    RepairPlan single_node_repair_plan(int failed_node,
                                       const std::vector<int>& helpers) const {
        return plan_single_repair(failed_node, helpers);
    }

    RepairPlan repair_plan(int failed_node,
                           const std::vector<int>& helpers) const {
        return plan_single_repair(failed_node, helpers);
    }

    // Performs the optimal single-node repair. The reader is called exactly
    // once for every request in the plan and never for any other sub-packet.
    Chunk repair(const RepairPlan& plan, const SubpacketReader& reader) const {
        validate_node(plan.failed_node);
        if (plan.reads.size() !=
            static_cast<std::size_t>(d()) * beta()) {
            throw Error("repair plan has an invalid read count");
        }

        std::vector<ReadRequest> targets;
        targets.reserve(alpha());
        for (std::size_t z = 0; z < alpha(); ++z) {
            targets.push_back(ReadRequest{plan.failed_node, z});
        }
        const detail::Matrix coefficients =
            solve_codeword_map(plan.reads, targets);

        std::vector<Chunk> values;
        values.reserve(plan.reads.size());
        std::size_t lane_width = 0;
        for (const ReadRequest& request : plan.reads) {
            Chunk value = reader(request.node, request.subpacket);
            if (lane_width == 0) {
                lane_width = value.size();
            } else if (value.size() != lane_width) {
                throw Error("reader returned sub-packets of unequal size");
            }
            values.push_back(std::move(value));
        }

        const std::size_t width = alpha() * lane_width;
        Chunk result(width, static_cast<Byte>(0));
        for (std::size_t target = 0; target < alpha(); ++target) {
            for (std::size_t source = 0; source < plan.reads.size();
                 ++source) {
                const Byte coeff = coefficients.at(target, source);
                if (coeff == 0) {
                    continue;
                }
                const Chunk& value = values[source];
                for (std::size_t lane = 0; lane < lane_width; ++lane) {
                    result[target * lane_width + lane] =
                        detail::GF256::add(
                            result[target * lane_width + lane],
                            detail::GF256::mul(coeff, value[lane]));
                }
            }
        }
        return result;
    }

    Chunk repair(int failed_node, const std::vector<int>& helpers,
                 const SubpacketReader& reader) const {
        return repair(plan_single_repair(failed_node, helpers), reader);
    }

    Chunk repair_node(int failed_node, const std::vector<int>& helpers,
                      const SubpacketReader& reader) const {
        return repair(failed_node, helpers, reader);
    }

    Chunk single_node_repair(int failed_node,
                             const std::vector<int>& helpers,
                             const SubpacketReader& reader) const {
        return repair(failed_node, helpers, reader);
    }

    // Selects d helpers from alive nodes and then repairs.
    Chunk repair_from_alive(int failed_node,
                            const std::vector<int>& alive_nodes,
                            const SubpacketReader& reader) const {
        const std::vector<int> helpers =
            choose_helpers(failed_node, alive_nodes);
        return repair(failed_node, helpers, reader);
    }

    // Reads a selected sub-packet from an already materialized chunk. This is
    // convenient for local tests and remains byte-for-byte compatible with
    // the network repair path.
    Chunk repair_from_chunks(int failed_node,
                             const std::vector<int>& helpers,
                             const Chunks& stored_chunks) const {
        if (stored_chunks.size() != static_cast<std::size_t>(n())) {
            throw Error("repair_from_chunks requires n chunks");
        }
        const RepairPlan plan = plan_single_repair(failed_node, helpers);
        std::size_t lane_width = 0;
        for (const ReadRequest& request : plan.reads) {
            const Chunk& chunk =
                stored_chunks[static_cast<std::size_t>(request.node)];
            if (chunk.empty()) {
                throw Error("helper chunk is missing");
            }
            const std::size_t candidate = chunk.size() / alpha();
            if (lane_width == 0) {
                lane_width = candidate;
            } else if (lane_width != candidate) {
                throw Error("helper chunks have unequal size");
            }
        }
        return repair(plan, [&stored_chunks, lane_width](int node,
                                                         std::size_t subpacket) {
            const Chunk& chunk =
                stored_chunks[static_cast<std::size_t>(node)];
            return Chunk(
                chunk.begin() + static_cast<std::ptrdiff_t>(
                                    subpacket * lane_width),
                chunk.begin() + static_cast<std::ptrdiff_t>(
                                    (subpacket + 1) * lane_width));
        });
    }

    // Checks that a proposed helper set is structurally valid. The mapping
    // solve performed during repair is the final authority on recoverability.
    void validate_helpers(int failed_node,
                          const std::vector<int>& helpers) const {
        validate_node(failed_node);
        if (static_cast<int>(helpers.size()) != d()) {
            throw Error("repair requires exactly d helper nodes");
        }
        std::vector<bool> seen(static_cast<std::size_t>(n()), false);
        seen[static_cast<std::size_t>(failed_node)] = true;
        for (int helper : helpers) {
            validate_node(helper);
            if (seen[static_cast<std::size_t>(helper)]) {
                throw Error("helper nodes must be distinct and exclude the failure");
            }
            seen[static_cast<std::size_t>(helper)] = true;
        }
    }

    int node_x(int node) const {
        validate_node(node);
        return node % q();
    }
    int node_y(int node) const {
        validate_node(node);
        return node / q();
    }
    std::size_t digit(std::size_t layer, int dimension) const {
        std::size_t divisor = 1;
        for (int i = 0; i < dimension; ++i) {
            divisor *= static_cast<std::size_t>(q());
        }
        return (layer / divisor) % static_cast<std::size_t>(q());
    }

private:
    Config config_;
    detail::Matrix mds_;  // n x k
    static constexpr Byte gamma_ = 2;

    void validate() const {
        if (config_.k <= 0) {
            throw Error("k must be positive");
        }
        if (config_.m < 2) {
            throw Error("m must be at least 2");
        }
        if (config_.d < config_.k ||
            config_.d > config_.k + config_.m - 1) {
            throw Error("d must satisfy k <= d <= k + m - 1");
        }
        if (config_.n() > 255) {
            throw Error("k + m must not exceed 255 for GF(2^8) MDS encoding");
        }
        if (config_.q() <= 0) {
            throw Error("invalid coupling factor q");
        }
        // Validate alpha with checked arithmetic as well.
        (void)detail::checked_power(static_cast<std::size_t>(config_.q()),
                                    config_.t());
    }

    void validate_node(int node) const {
        if (node < 0 || node >= n()) {
            throw Error("node index is out of range");
        }
    }

    bool active_node(int x, int y) const {
        if (x < 0 || y < 0 || x >= q() || y >= t()) {
            return false;
        }
        const int node = y * q() + x;
        return node >= 0 && node < n();
    }

    static std::size_t common_width(const Chunks& chunks) {
        if (chunks.empty()) {
            throw Error("at least one chunk is required");
        }
        return chunks.front().size();
    }

    void build_mds_generator() {
        const std::size_t rows = static_cast<std::size_t>(n());
        const std::size_t cols = static_cast<std::size_t>(k());
        detail::Matrix vandermonde(rows, cols);
        for (std::size_t row = 0; row < rows; ++row) {
            const Byte point = static_cast<Byte>(row + 1);
            Byte power = 1;
            for (std::size_t col = 0; col < cols; ++col) {
                vandermonde.at(row, col) = power;
                power = detail::GF256::mul(power, point);
            }
        }
        detail::Matrix top(cols, cols);
        for (std::size_t row = 0; row < cols; ++row) {
            for (std::size_t col = 0; col < cols; ++col) {
                top.at(row, col) = vandermonde.at(row, col);
            }
        }
        detail::Matrix top_inverse;
        if (!detail::invert(top, top_inverse)) {
            throw Error("failed to build systematic MDS generator");
        }
        mds_ = detail::mat_mul(vandermonde, top_inverse);
    }

    void add_mds_row(std::vector<Byte>& row, int node, std::size_t layer,
                     Byte coefficient) const {
        if (coefficient == 0) {
            return;
        }
        for (int data_node = 0; data_node < k(); ++data_node) {
            const Byte mds_coeff =
                mds_.at(static_cast<std::size_t>(node),
                        static_cast<std::size_t>(data_node));
            if (mds_coeff == 0) {
                continue;
            }
            const std::size_t column =
                static_cast<std::size_t>(data_node) * alpha() + layer;
            row[column] = detail::GF256::add(
                row[column], detail::GF256::mul(coefficient, mds_coeff));
        }
    }

    void build_codeword_row(int node, std::size_t layer,
                            std::vector<Byte>& row) const {
        row.assign(static_cast<std::size_t>(k()) * alpha(),
                   static_cast<Byte>(0));
        const int x = node_x(node);
        const int y = node_y(node);
        const std::size_t z_y = digit(layer, y);
        const int companion_x = static_cast<int>(z_y);
        const int companion_node = y * q() + companion_x;
        const bool paired =
            companion_x != x && active_node(companion_x, y);

        const Byte determinant =
            detail::GF256::sub(1, detail::GF256::mul(gamma_, gamma_));
        const Byte inverse_determinant = detail::GF256::inv(determinant);
        const Byte scale = detail::GF256::mul(gamma_, inverse_determinant);

        add_mds_row(row, node, layer,
                    paired ? inverse_determinant : static_cast<Byte>(1));
        if (paired) {
            std::size_t place = 1;
            for (int dimension = 0; dimension < y; ++dimension) {
                place *= static_cast<std::size_t>(q());
            }
            const std::size_t companion_layer =
                layer + static_cast<std::size_t>(x - companion_x) * place;
            add_mds_row(row, companion_node, companion_layer, scale);
        }
    }

    void apply_pft(std::vector<Byte>& layers) const {
        const Byte determinant =
            detail::GF256::sub(1, detail::GF256::mul(gamma_, gamma_));
        const Byte inverse_determinant = detail::GF256::inv(determinant);

        for (std::size_t layer = 0; layer < alpha(); ++layer) {
            for (int node = 0; node < n(); ++node) {
                const int x = node_x(node);
                const int y = node_y(node);
                const int companion_x = static_cast<int>(digit(layer, y));
                if (companion_x == x || !active_node(companion_x, y)) {
                    continue;  // unpaired: C = U
                }
                const int companion_node = y * q() + companion_x;
                std::size_t place = 1;
                for (int dimension = 0; dimension < y; ++dimension) {
                    place *= static_cast<std::size_t>(q());
                }
                const std::size_t companion_layer =
                    layer + static_cast<std::size_t>(x - companion_x) * place;

                const std::size_t p =
                    static_cast<std::size_t>(node) * alpha() + layer;
                const std::size_t p_star =
                    static_cast<std::size_t>(companion_node) * alpha() +
                    companion_layer;
                // Process only the canonical member of each pair.
                if (p > p_star) {
                    continue;
                }
                const Byte u = layers[p];
                const Byte u_star = layers[p_star];
                layers[p] = detail::GF256::mul(
                    inverse_determinant,
                    detail::GF256::sub(
                        u, detail::GF256::mul(gamma_, u_star)));
                layers[p_star] = detail::GF256::mul(
                    inverse_determinant,
                    detail::GF256::sub(
                        u_star, detail::GF256::mul(gamma_, u)));
            }
        }
    }

    void apply_prt(std::vector<Byte>& layers) const {
        for (std::size_t layer = 0; layer < alpha(); ++layer) {
            for (int node = 0; node < n(); ++node) {
                const int x = node_x(node);
                const int y = node_y(node);
                const int companion_x = static_cast<int>(digit(layer, y));
                if (companion_x == x || !active_node(companion_x, y)) {
                    continue;
                }
                const int companion_node = y * q() + companion_x;
                std::size_t place = 1;
                for (int dimension = 0; dimension < y; ++dimension) {
                    place *= static_cast<std::size_t>(q());
                }
                const std::size_t companion_layer =
                    layer + static_cast<std::size_t>(x - companion_x) * place;
                const std::size_t p =
                    static_cast<std::size_t>(node) * alpha() + layer;
                const std::size_t p_star =
                    static_cast<std::size_t>(companion_node) * alpha() +
                    companion_layer;
                if (p > p_star) {
                    continue;
                }
                const Byte c = layers[p];
                const Byte c_star = layers[p_star];
                layers[p] = detail::GF256::add(
                    c, detail::GF256::mul(gamma_, c_star));
                layers[p_star] = detail::GF256::add(
                    c_star, detail::GF256::mul(gamma_, c));
            }
        }
    }

    Chunks transform_chunks(const Chunks& chunks, bool forward) const {
        if (chunks.size() != static_cast<std::size_t>(n())) {
            throw Error("transform requires n chunks");
        }
        if (chunks.empty()) {
            return chunks;
        }
        const std::size_t width = chunks.front().size();
        if (width % alpha() != 0) {
            throw Error("chunk size must be divisible by alpha");
        }
        for (const Chunk& chunk : chunks) {
            if (chunk.size() != width) {
                throw Error("transform chunks must have equal size");
            }
        }
        const std::size_t lane_width = width / alpha();
        Chunks result = chunks;
        std::vector<Byte> layers(static_cast<std::size_t>(n()) * alpha());
        for (std::size_t lane = 0; lane < lane_width; ++lane) {
            for (int node = 0; node < n(); ++node) {
                for (std::size_t z = 0; z < alpha(); ++z) {
                    layers[static_cast<std::size_t>(node) * alpha() + z] =
                        chunks[static_cast<std::size_t>(node)]
                               [z * lane_width + lane];
                }
            }
            if (forward) {
                apply_pft(layers);
            } else {
                apply_prt(layers);
            }
            for (int node = 0; node < n(); ++node) {
                for (std::size_t z = 0; z < alpha(); ++z) {
                    result[static_cast<std::size_t>(node)]
                          [z * lane_width + lane] =
                        layers[static_cast<std::size_t>(node) * alpha() + z];
                }
            }
        }
        return result;
    }

    detail::Matrix solve_codeword_map(
        const std::vector<ReadRequest>& observations,
        const std::vector<ReadRequest>& targets) const {
        const std::size_t kalpha =
            static_cast<std::size_t>(k()) * alpha();
        const std::size_t source_count = observations.size();
        const std::size_t target_count = targets.size();

        detail::Matrix source(source_count, kalpha);
        for (std::size_t row = 0; row < source_count; ++row) {
            std::vector<Byte> codeword_row;
            build_codeword_row(observations[row].node,
                               observations[row].subpacket, codeword_row);
            std::copy(codeword_row.begin(), codeword_row.end(),
                      source.values.begin() +
                          static_cast<std::ptrdiff_t>(row * kalpha));
        }

        detail::Matrix target(target_count, kalpha);
        for (std::size_t row = 0; row < target_count; ++row) {
            std::vector<Byte> codeword_row;
            build_codeword_row(targets[row].node, targets[row].subpacket,
                               codeword_row);
            std::copy(codeword_row.begin(), codeword_row.end(),
                      target.values.begin() +
                          static_cast<std::ptrdiff_t>(row * kalpha));
        }

        std::vector<std::vector<Byte>> basis;
        std::vector<std::vector<Byte>> basis_combination;
        std::vector<std::size_t> pivots;
        basis.reserve(std::min(source_count, kalpha));
        basis_combination.reserve(std::min(source_count, kalpha));
        pivots.reserve(std::min(source_count, kalpha));

        for (std::size_t source_row = 0; source_row < source_count;
             ++source_row) {
            std::vector<Byte> row(
                source.values.begin() +
                    static_cast<std::ptrdiff_t>(source_row * kalpha),
                source.values.begin() +
                    static_cast<std::ptrdiff_t>((source_row + 1) * kalpha));
            std::vector<Byte> combination(source_count,
                                          static_cast<Byte>(0));
            combination[source_row] = 1;

            for (std::size_t b = 0; b < basis.size(); ++b) {
                const Byte factor = row[pivots[b]];
                if (factor == 0) {
                    continue;
                }
                for (std::size_t col = 0; col < kalpha; ++col) {
                    row[col] = detail::GF256::add(
                        row[col],
                        detail::GF256::mul(factor, basis[b][col]));
                }
                for (std::size_t col = 0; col < source_count; ++col) {
                    combination[col] = detail::GF256::add(
                        combination[col],
                        detail::GF256::mul(factor, basis_combination[b][col]));
                }
            }

            std::size_t pivot = 0;
            while (pivot < kalpha && row[pivot] == 0) {
                ++pivot;
            }
            if (pivot == kalpha) {
                continue;
            }
            const Byte scale = detail::GF256::inv(row[pivot]);
            for (std::size_t col = pivot; col < kalpha; ++col) {
                row[col] = detail::GF256::mul(row[col], scale);
            }
            for (std::size_t col = 0; col < source_count; ++col) {
                combination[col] =
                    detail::GF256::mul(combination[col], scale);
            }
            pivots.push_back(pivot);
            basis.push_back(std::move(row));
            basis_combination.push_back(std::move(combination));
        }

        detail::Matrix coefficients(target_count, source_count);
        for (std::size_t target_row = 0; target_row < target_count;
             ++target_row) {
            std::vector<Byte> row(
                target.values.begin() +
                    static_cast<std::ptrdiff_t>(target_row * kalpha),
                target.values.begin() +
                    static_cast<std::ptrdiff_t>((target_row + 1) * kalpha));
            std::vector<Byte> target_combination(basis.size(),
                                                 static_cast<Byte>(0));

            for (std::size_t b = 0; b < basis.size(); ++b) {
                const Byte factor = row[pivots[b]];
                if (factor == 0) {
                    continue;
                }
                for (std::size_t col = 0; col < kalpha; ++col) {
                    row[col] = detail::GF256::add(
                        row[col],
                        detail::GF256::mul(factor, basis[b][col]));
                }
                target_combination[b] = detail::GF256::add(
                    target_combination[b], factor);
            }

            for (std::size_t col = 0; col < kalpha; ++col) {
                if (row[col] != 0) {
                    throw Error(
                        "requested CLAY symbols are outside the helper span");
                }
            }
            for (std::size_t b = 0; b < basis.size(); ++b) {
                if (target_combination[b] == 0) {
                    continue;
                }
                for (std::size_t source_col = 0;
                     source_col < source_count; ++source_col) {
                    if (basis_combination[b][source_col] == 0) {
                        continue;
                    }
                    coefficients.at(target_row, source_col) =
                        detail::GF256::add(
                            coefficients.at(target_row, source_col),
                            detail::GF256::mul(target_combination[b],
                                               basis_combination[b]
                                                   [source_col]));
                }
            }
        }
        return coefficients;
    }
};

// Public finite-field and transform helpers make the construction easy to
// validate and reuse without exposing implementation-only matrix storage.
inline Byte gf_add(Byte a, Byte b) { return detail::GF256::add(a, b); }
inline Byte gf_mul(Byte a, Byte b) { return detail::GF256::mul(a, b); }
inline Byte gf_inv(Byte a) { return detail::GF256::inv(a); }

using Codec = ClayCode;
using Clay = ClayCode;
using ClayCodec = ClayCode;

inline Chunks encode(const ClayCode& codec, const Chunks& data_chunks) {
    return codec.encode(data_chunks);
}

inline Chunks decode(const ClayCode& codec, const Chunks& stored_chunks) {
    return codec.decode(stored_chunks);
}

inline Chunks decode_all(const ClayCode& codec, const Chunks& stored_chunks) {
    return codec.decode_all(stored_chunks);
}

}  // namespace clay

#ifndef CLAY_NO_GLOBAL_ALIASES
using clay::Chunk;
using clay::Chunks;
using clay::ClayCode;
using clay::ClayCodec;
using clay::Config;
using clay::ReadRequest;
using clay::RepairPlan;
#endif

#endif  // CLAY_CLAY_HPP
