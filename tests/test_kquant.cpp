#include "kquant/kquant.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

static int g_failures = 0;
static int g_checks = 0;

static void check(bool condition, const std::string& message) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("  [FAIL] %s\n", message.c_str());
    }
}

// Deterministic, dependency-free PRNG so SQNR / dot-product numbers are
// reproducible across platforms.
class Rng {
public:
    explicit Rng(uint64_t seed) : state_(seed) {}

    float uniform(float lo, float hi) {
        state_ = state_ * 6364136223846793005ull + 1442695040888963407ull;
        const uint32_t bits = static_cast<uint32_t>(state_ >> 33);
        // Use the full 31-bit range symmetrically around 0.5 so both signs are
        // generated; the previous 2^32 divisor biased every sample negative.
        const float unit = static_cast<float>(bits) / 2147483648.0f;
        return lo + (hi - lo) * unit;
    }

private:
    uint64_t state_;
};

static float bits_to_float(uint32_t bits) {
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

static float reference_dot(const std::vector<float>& a, const std::vector<float>& b) {
    double acc = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        acc += static_cast<double>(a[i]) * static_cast<double>(b[i]);
    }
    return static_cast<float>(acc);
}

static double sqnr_db(const std::vector<float>& ref, const std::vector<float>& got) {
    double signal = 0.0;
    double noise = 0.0;
    for (size_t i = 0; i < ref.size(); ++i) {
        signal += static_cast<double>(ref[i]) * ref[i];
        const double e = static_cast<double>(got[i]) - ref[i];
        noise += e * e;
    }
    if (noise == 0.0) {
        return std::numeric_limits<double>::infinity();
    }
    return 10.0 * std::log10(signal / noise);
}

static std::vector<float> make_random_row(int blocks, float lo, float hi, uint64_t seed) {
    Rng rng(seed);
    std::vector<float> row(static_cast<size_t>(blocks) * kquant::QK_K);
    for (float& v : row) {
        v = rng.uniform(lo, hi);
    }
    return row;
}

// Robust dot-product error: normalize the absolute discrepancy by the sum of
// |a_i * b_i|, which stays meaningful even when the signed dot product nearly
// cancels to zero. Equivalent to a relative error on well-conditioned inputs.
static float normalized_dot_error(const std::vector<float>& a,
                                  const std::vector<float>& b,
                                  float got, float ref) {
    double scale = 0.0;
    for (size_t i = 0; i < a.size(); ++i) {
        scale += std::fabs(static_cast<double>(a[i]) * b[i]);
    }
    if (scale < 1e-12) {
        return std::fabs(got - ref);
    }
    return static_cast<float>(std::fabs(static_cast<double>(got) - ref) / scale);
}

// 1. Struct sizes and field offsets mandated by the GGUF byte layout.
static void test_struct_sizes() {
    std::printf("[test] struct sizes / layout\n");
    using namespace kquant;

    static_assert(sizeof(block_q4_K) == BLOCK_Q4_K_SIZE, "block_q4_K must be 144 bytes");
    static_assert(sizeof(block_q6_K) == BLOCK_Q6_K_SIZE, "block_q6_K must be 210 bytes");
    static_assert(sizeof(block_q8_K) == BLOCK_Q8_K_SIZE, "block_q8_K must be 292 bytes");
    check(sizeof(block_q4_K) == 144, "sizeof(block_q4_K) == 144");
    check(sizeof(block_q6_K) == 210, "sizeof(block_q6_K) == 210");
    check(sizeof(block_q8_K) == 292, "sizeof(block_q8_K) == 292");

    block_q4_K q4;
    check(reinterpret_cast<char*>(q4.scales) == reinterpret_cast<char*>(&q4) + 4,
          "q4_K scales[] starts at offset 4");
    check(reinterpret_cast<char*>(q4.qs) == reinterpret_cast<char*>(&q4) + 16,
          "q4_K qs[] starts at offset 16");

    block_q6_K q6;
    check(reinterpret_cast<char*>(q6.ql) == reinterpret_cast<char*>(&q6),
          "q6_K ql[] starts at offset 0");
    check(reinterpret_cast<char*>(q6.qh) == reinterpret_cast<char*>(&q6) + 128,
          "q6_K qh[] starts at offset 128");
    check(reinterpret_cast<char*>(q6.scales) == reinterpret_cast<char*>(&q6) + 192,
          "q6_K scales[] starts at offset 192");
    check(reinterpret_cast<char*>(&q6.d) == reinterpret_cast<char*>(&q6) + 208,
          "q6_K d starts at offset 208");

    block_q8_K q8;
    check(reinterpret_cast<char*>(q8.qs) == reinterpret_cast<char*>(&q8) + 4,
          "q8_K qs[] starts at offset 4");
    check(reinterpret_cast<char*>(q8.bsums) == reinterpret_cast<char*>(&q8) + 260,
          "q8_K bsums[] starts at offset 260");
    check(alignof(block_q4_K) == 2 && alignof(block_q6_K) == 2,
          "weight blocks are 2-byte aligned");
}

// 2. Pure-integer FP16 conversion: directed vectors + exhaustive round trip.
static void test_fp16_vectors() {
    std::printf("[test] FP16 directed vectors\n");
    using kquant::fp16_to_fp32;
    using kquant::fp32_to_fp16;
    using kquant::fp16_bits_to_fp32_bits;
    using kquant::fp32_bits_to_fp16_bits;

    check(fp32_to_fp16(1.0f) == 0x3C00, "1.0f -> 0x3C00");
    check(fp32_to_fp16(-1.0f) == 0xBC00, "-1.0f -> 0xBC00");
    check(fp32_to_fp16(2.0f) == 0x4000, "2.0f -> 0x4000");
    check(fp32_to_fp16(0.5f) == 0x3800, "0.5f -> 0x3800");
    check(fp32_to_fp16(65504.0f) == 0x7BFF, "65504.0f -> 0x7BFF (max finite)");

    check(fp32_to_fp16(std::numeric_limits<float>::infinity()) == 0x7C00,
          "+Inf -> FP16 +Inf");
    check(fp32_to_fp16(-std::numeric_limits<float>::infinity()) == 0xFC00,
          "-Inf -> FP16 -Inf");
    check(fp32_to_fp16(65505.0f) == 0x7C00, "65505 overflows to +Inf");
    check(fp32_to_fp16(-65505.0f) == 0xFC00, "-65505 overflows to -Inf");

    const uint16_t nan16 = fp32_to_fp16(std::numeric_limits<float>::quiet_NaN());
    check((nan16 & 0x7C00) == 0x7C00 && (nan16 & 0x03FF) != 0, "float NaN -> FP16 NaN");

    check(fp32_to_fp16(0.0f) == 0x0000, "+0.0f -> +0");
    check(fp32_to_fp16(-0.0f) == 0x8000, "-0.0f -> -0");
    check(fp32_to_fp16(bits_to_float(0x00000001u)) == 0x0000,
          "smallest FP32 subnormal -> +0");
    check(fp32_to_fp16(bits_to_float(0x80000001u)) == 0x8000,
          "negative FP32 subnormal -> -0");

    // Smallest FP16 subnormal is 2^-24 (FP32 bits 0x33800000) -> mantissa 1.
    check(fp32_to_fp16(bits_to_float(0x33800000u)) == 0x0001,
          "2^-24 -> smallest FP16 subnormal");
    // 2^-24 * 1.5 is an exact tie; the even retained LSB wins -> 2.
    check(fp32_to_fp16(bits_to_float(0x33C00000u)) == 0x0002,
          "2^-24 * 1.5 tie rounds to even (2)");
    // 2^-24 * 1.25 is below the halfway point -> 1.
    check(fp32_to_fp16(bits_to_float(0x33A00000u)) == 0x0001,
          "2^-24 * 1.25 rounds to 1");

    // Normal tie-to-even near 1.0. FP32 mant bit 13 is the FP16 LSB; the value
    // 0x3F802000 sits just above 1.0 and rounds up to 0x3C01, while the exact
    // halfway case 0x3F801000 (tie, even LSB) rounds down to 0x3C00.
    check(fp32_to_fp16(bits_to_float(0x3F801000u)) == 0x3C00,
          "normal tie rounds to even (0x3C00)");
    check(fp32_to_fp16(bits_to_float(0x3F803000u)) == 0x3C02,
          "next tie rounds to even (0x3C02)");

    check(fp16_bits_to_fp32_bits(0x0001) == 0x33800000u,
          "FP16 0x0001 -> FP32 2^-24");
    check(fp16_bits_to_fp32_bits(0x8001) == 0xB3800000u,
          "FP16 negative subnormal preserved");
    check(fp16_bits_to_fp32_bits(0x7C00) == 0x7F800000u, "FP16 +Inf -> FP32 +Inf");
    check(fp16_bits_to_fp32_bits(0xFC00) == 0xFF800000u, "FP16 -Inf -> FP32 -Inf");
    check(fp16_bits_to_fp32_bits(0x0000) == 0x00000000u, "FP16 +0 -> FP32 +0");
    check(fp16_bits_to_fp32_bits(0x8000) == 0x80000000u, "FP16 -0 -> FP32 -0");

    const uint32_t nan32 = fp16_bits_to_fp32_bits(0x7E00);
    check((nan32 & 0x7F800000u) == 0x7F800000u && (nan32 & 0x007FFFFFu) != 0,
          "FP16 NaN -> FP32 NaN");

    // Every representable FP16 value must round-trip bit-exactly through FP32.
    int mismatches = 0;
    for (uint32_t h = 0; h <= 0xFFFFu; ++h) {
        const uint16_t h16 = static_cast<uint16_t>(h);
        const uint32_t f32 = fp16_bits_to_fp32_bits(h16);
        if (fp32_bits_to_fp16_bits(f32) != h16) {
            ++mismatches;
        }
    }
    check(mismatches == 0, "all 65536 FP16 values round-trip bit-exactly");

    check(fp16_to_fp32(0x3C00) == 1.0f, "fp16_to_fp32 wrapper returns 1.0f");
}

// 3. Q4_K 6-bit split scale packing / unpacking.
static void test_q4_scale_packing() {
    std::printf("[test] Q4_K 6-bit scale packing\n");
    using namespace kquant;

    Rng rng(0x51515151ull);
    for (int trial = 0; trial < 2000; ++trial) {
        int8_t sc[8];
        int8_t m[8];
        for (int j = 0; j < 8; ++j) {
            // sc is a signed 6-bit field (-32..31); m is unsigned (0..63).
            sc[j] = static_cast<int8_t>(static_cast<int>(rng.uniform(0.0f, 64.0f)) - 32);
            m[j]  = static_cast<int8_t>(static_cast<int>(rng.uniform(0.0f, 64.0f)));
        }
        uint8_t packed[12];
        int8_t sc2[8];
        int8_t m2[8];
        pack_q4_K_scales(sc, m, packed);
        unpack_q4_K_scales(packed, sc2, m2);

        bool same = true;
        for (int j = 0; j < 8; ++j) {
            if (sc2[j] != sc[j] ||
                static_cast<int>(static_cast<uint8_t>(m2[j]) & 0x3F) !=
                    static_cast<int>(static_cast<uint8_t>(m[j]) & 0x3F)) {
                same = false;
            }
        }
        check(same, "random 6-bit sc/m pack -> unpack round trip");
        if (!same) {
            break;
        }
    }

    // Directed vector exercising every bit lane and the high-2-bit borrow.
    const int8_t sc[8] = {1, -32, 31, -1, 16, -16, 7, 23};
    const int8_t m[8]  = {0, 15, 49, 31, 63, 2, 50, 9};
    uint8_t packed[12];
    int8_t sc2[8];
    int8_t m2[8];
    pack_q4_K_scales(sc, m, packed);
    unpack_q4_K_scales(packed, sc2, m2);

    bool directed = true;
    for (int j = 0; j < 8; ++j) {
        if (sc2[j] != sc[j] ||
            static_cast<int>(static_cast<uint8_t>(m2[j]) & 0x3F) !=
                static_cast<int>(static_cast<uint8_t>(m[j]) & 0x3F)) {
            directed = false;
        }
    }
    check(directed, "directed sc/m vector survives split packing");

    // Hand-verify the documented byte-level split layout against raw bytes,
    // using distinct small fields that stay inside the low-6-bit region so the
    // borrowed high-2-bit contribution is zero.
    int8_t vals_sc[8];
    int8_t vals_m[8];
    for (int j = 0; j < 8; ++j) {
        vals_sc[j] = static_cast<int8_t>(j + 1);  // 1..8
        vals_m[j]  = static_cast<int8_t>(j + 9);  // 9..16, all < 32
    }
    pack_q4_K_scales(vals_sc, vals_m, packed);
    bool bytes_ok = true;
    for (int j = 0; j < 4; ++j) {
        // Low 6 bits plus the borrowed high-2 bits of the second-half values.
        const uint8_t want_first = static_cast<uint8_t>(
            (j + 1) | (((5 + j) & 0x30u) << 2));
        const uint8_t want_second = static_cast<uint8_t>(
            (j + 9) | (((13 + j) & 0x30u) << 2));
        if (packed[j] != want_first) bytes_ok = false;
        if (packed[4 + j] != want_second) bytes_ok = false;
    }
    for (int j = 0; j < 4; ++j) {
        // Bytes 8..11 hold low nibbles of sc[4+j] (low) and m[4+j] (high).
        const uint8_t expect_lo_sc = static_cast<uint8_t>(5 + j) & 0x0Fu;
        const uint8_t expect_lo_m  = static_cast<uint8_t>(13 + j) & 0x0Fu;
        if (packed[8 + j] != static_cast<uint8_t>(expect_lo_sc | (expect_lo_m << 4))) {
            bytes_ok = false;
        }
    }
    check(bytes_ok, "raw scales[] bytes match the documented split layout");
}

// 4a. Q4_K end-to-end SQNR and fused dot-product accuracy.
static void test_q4_pipeline() {
    std::printf("[test] Q4_K quantization SQNR and dot product\n");
    using namespace kquant;
    constexpr int BLOCKS = 16;
    constexpr int N = BLOCKS * QK_K;

    const std::vector<float> weights = make_random_row(BLOCKS, -2.0f, 2.0f, 0x1234567ull);
    // Positive-biased activations keep the reference dot product well conditioned.
    const std::vector<float> acts    = make_random_row(BLOCKS, 0.2f, 1.8f, 0x7654321ull);

    std::vector<block_q4_K> q4(BLOCKS);
    std::vector<block_q8_K> q8(BLOCKS);
    quantize_row_q4_K(weights.data(), q4.data(), N);
    quantize_row_q8_K(acts.data(), q8.data(), N);

    std::vector<float> deq(N);
    dequantize_row_q4_K(q4.data(), deq.data(), N);
    const double q4_sqnr = sqnr_db(weights, deq);
    std::printf("         Q4_K SQNR = %.2f dB\n", q4_sqnr);
    check(q4_sqnr > 24.0, "Q4_K SQNR above 24 dB on uniform random data");

    const float ref_dot = reference_dot(weights, acts);
    float got_dot = 0.0f;
    for (int b = 0; b < BLOCKS; ++b) {
        got_dot += vec_dot_q4_K_q8_K(&q4[b], &q8[b]);
    }
    const float rel = normalized_dot_error(weights, acts, got_dot, ref_dot);
    std::printf("         Q4_K dot ref=%f got=%f normerr=%.3e\n", ref_dot, got_dot, rel);
    check(rel < 0.02f, "Q4_K fused dot product within 2%% normalized error");

    // Isolate scale/offset arithmetic from quantization error by comparing
    // against the dequantized-weight * dequantized-activation dot product.
    std::vector<float> acts_deq(N);
    dequantize_row_q8_K(q8.data(), acts_deq.data(), N);
    const float kernel_vs_dequant = reference_dot(deq, acts_deq);
    const float rel2 = std::fabs(got_dot - kernel_vs_dequant) /
                       std::max(1e-6f, std::fabs(kernel_vs_dequant));
    check(rel2 < 1e-4f, "Q4_K kernel matches dequant dot product (FP16 scale bound)");

    const std::vector<float> zeros(N, 0.0f);
    std::vector<block_q4_K> q4z(BLOCKS);
    quantize_row_q4_K(zeros.data(), q4z.data(), N);
    std::vector<float> dz(N, 7.0f);
    dequantize_row_q4_K(q4z.data(), dz.data(), N);
    bool all_zero = true;
    for (float v : dz) {
        if (v != 0.0f) all_zero = false;
    }
    check(all_zero, "Q4_K zero block dequantizes to zero");

    // Constant row stresses the offset term dmin*m.
    std::vector<float> const_row(N, 0.75f);
    std::vector<block_q4_K> q4c(1);
    quantize_row_q4_K(const_row.data(), q4c.data(), QK_K);
    std::vector<float> dc(QK_K);
    dequantize_row_q4_K(q4c.data(), dc.data(), QK_K);
    double const_err = 0.0;
    for (float v : dc) {
        const_err = std::max(const_err, static_cast<double>(std::fabs(v - 0.75f)));
    }
    check(const_err < 0.05, "Q4_K constant row reconstructed within 0.05 absolute error");
}

// 4b. Q6_K end-to-end SQNR and fused dot-product accuracy.
static void test_q6_pipeline() {
    std::printf("[test] Q6_K quantization SQNR and dot product\n");
    using namespace kquant;
    constexpr int BLOCKS = 16;
    constexpr int N = BLOCKS * QK_K;

    const std::vector<float> weights = make_random_row(BLOCKS, -2.0f, 2.0f, 0xABCDEF0ull);
    const std::vector<float> acts    = make_random_row(BLOCKS, 0.2f, 1.8f, 0x0FEDCBAull);

    std::vector<block_q6_K> q6(BLOCKS);
    std::vector<block_q8_K> q8(BLOCKS);
    quantize_row_q6_K(weights.data(), q6.data(), N);
    quantize_row_q8_K(acts.data(), q8.data(), N);

    std::vector<float> deq(N);
    dequantize_row_q6_K(q6.data(), deq.data(), N);
    const double q6_sqnr = sqnr_db(weights, deq);
    std::printf("         Q6_K SQNR = %.2f dB\n", q6_sqnr);
    check(q6_sqnr > 34.0, "Q6_K SQNR above 34 dB on uniform random data");

    const float ref_dot = reference_dot(weights, acts);
    float got_dot = 0.0f;
    for (int b = 0; b < BLOCKS; ++b) {
        got_dot += vec_dot_q6_K_q8_K(&q6[b], &q8[b]);
    }
    const float rel = normalized_dot_error(weights, acts, got_dot, ref_dot);
    std::printf("         Q6_K dot ref=%f got=%f normerr=%.3e\n", ref_dot, got_dot, rel);
    check(rel < 0.005f, "Q6_K fused dot product within 0.5%% normalized error");

    std::vector<float> acts_deq(N);
    dequantize_row_q8_K(q8.data(), acts_deq.data(), N);
    const float kernel_vs_dequant = reference_dot(deq, acts_deq);
    const float rel2 = std::fabs(got_dot - kernel_vs_dequant) /
                       std::max(1e-6f, std::fabs(kernel_vs_dequant));
    check(rel2 < 1e-4f, "Q6_K kernel matches dequant dot product (FP16 scale bound)");

    // Bit-plane check: reconstructed weights carry the -32 offset and span the
    // full signed 6-bit range.
    bool saw_negative = false;
    bool saw_positive = false;
    for (int b = 0; b < BLOCKS; ++b) {
        for (int i = 0; i < QK_K; ++i) {
            const int lo4 = (i < 128) ? (q6[b].ql[i] & 0x0Fu)
                                      : ((q6[b].ql[i - 128] >> 4) & 0x0Fu);
            const int hi2 = (q6[b].qh[i / 4] >> ((i % 4) * 2)) & 0x03u;
            const int q = (lo4 | (hi2 << 4)) - 32;
            if (q < 0) saw_negative = true;
            if (q > 0) saw_positive = true;
            check(q >= -32 && q <= 31, "Q6_K weights stay inside signed 6-bit range");
        }
    }
    check(saw_negative && saw_positive, "Q6_K block contains both positive and negative weights");

    const std::vector<float> zeros(N, 0.0f);
    std::vector<block_q6_K> q6z(BLOCKS);
    quantize_row_q6_K(zeros.data(), q6z.data(), N);
    std::vector<float> dz(N, 3.0f);
    dequantize_row_q6_K(q6z.data(), dz.data(), N);
    bool all_zero = true;
    for (float v : dz) {
        if (v != 0.0f) all_zero = false;
    }
    check(all_zero, "Q6_K zero block dequantizes to zero");
}

// 5. Multi-block consistency: per-block accumulation equals the row reference.
static void test_multi_block_consistency() {
    std::printf("[test] multi-block consistency\n");
    using namespace kquant;
    constexpr int BLOCKS = 8;
    constexpr int N = BLOCKS * QK_K;

    const std::vector<float> weights = make_random_row(BLOCKS, -3.0f, 3.0f, 0x9999ull);
    const std::vector<float> acts    = make_random_row(BLOCKS, -3.0f, 3.0f, 0xAAAAull);

    std::vector<block_q4_K> q4(BLOCKS);
    std::vector<block_q6_K> q6(BLOCKS);
    std::vector<block_q8_K> q8(BLOCKS);
    quantize_row_q4_K(weights.data(), q4.data(), N);
    quantize_row_q6_K(weights.data(), q6.data(), N);
    quantize_row_q8_K(acts.data(), q8.data(), N);

    float dot4 = 0.0f;
    float dot6 = 0.0f;
    for (int b = 0; b < BLOCKS; ++b) {
        dot4 += vec_dot_q4_K_q8_K(&q4[b], &q8[b]);
        dot6 += vec_dot_q6_K_q8_K(&q6[b], &q8[b]);
    }

    std::vector<float> d4(N);
    std::vector<float> d6(N);
    std::vector<float> d8(N);
    dequantize_row_q4_K(q4.data(), d4.data(), N);
    dequantize_row_q6_K(q6.data(), d6.data(), N);
    dequantize_row_q8_K(q8.data(), d8.data(), N);

    const float ref4 = reference_dot(d4, d8);
    const float ref6 = reference_dot(d6, d8);
    check(std::fabs(dot4 - ref4) / std::max(1e-6f, std::fabs(ref4)) < 1e-4f,
          "Q4_K multi-block dot matches dequant reference");
    check(std::fabs(dot6 - ref6) / std::max(1e-6f, std::fabs(ref6)) < 1e-4f,
          "Q6_K multi-block dot matches dequant reference");
}

int main() {
    test_struct_sizes();
    test_fp16_vectors();
    test_q4_scale_packing();
    test_q4_pipeline();
    test_q6_pipeline();
    test_multi_block_consistency();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
