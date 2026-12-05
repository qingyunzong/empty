#include "fp8/delayed_scaling.hpp"
#include "fp8/fp8_codec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void check_condition(bool condition,
                      const char* expression,
                      const char* file,
                      int line) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::cerr << "CHECK FAILED at " << file << ':' << line << ": "
              << expression << '\n';
  }
}

#define CHECK(condition) \
  check_condition(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

#define CHECK_EQ(actual, expected) CHECK((actual) == (expected))

bool nearly_equal(float actual, float expected, float tolerance = 1.0e-6F) {
  const float magnitude =
      std::max(1.0F, std::max(std::fabs(actual), std::fabs(expected)));
  return std::fabs(actual - expected) <= tolerance * magnitude;
}

#define CHECK_NEAR(actual, expected) \
  CHECK(nearly_equal(static_cast<float>(actual), static_cast<float>(expected)))

std::uint32_t float_bit_pattern(float value) {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

bool same_float_bits(float lhs, float rhs) {
  return float_bit_pattern(lhs) == float_bit_pattern(rhs);
}

std::vector<std::uint8_t> finite_positive_codes(fp8::Fp8Format format) {
  std::vector<std::uint8_t> codes;
  for (int code = 0; code <= 0x7F; ++code) {
    const auto byte = static_cast<std::uint8_t>(code);
    if (std::isfinite(fp8::decode_fp8(format, byte))) {
      codes.push_back(byte);
    }
  }
  return codes;
}

void test_exhaustive_byte_round_trip() {
  const fp8::Fp8Format formats[] = {fp8::Fp8Format::E4M3,
                                    fp8::Fp8Format::E5M2};
  for (fp8::Fp8Format format : formats) {
    for (int code = 0; code < 256; ++code) {
      const auto byte = static_cast<std::uint8_t>(code);
      const float decoded = fp8::decode_fp8(format, byte);
      const std::uint8_t reencoded = fp8::encode_fp8(format, decoded);
      CHECK_EQ(reencoded, byte);
      CHECK(same_float_bits(fp8::decode_fp8(format, reencoded), decoded));
    }
  }
}

void test_format_special_values_and_ranges() {
  int e4_finite = 0;
  int e4_nan = 0;
  for (int code = 0; code < 256; ++code) {
    const auto byte = static_cast<std::uint8_t>(code);
    const float value = fp8::decode_e4m3(byte);
    if (fp8::is_e4m3_nan_code(byte)) {
      ++e4_nan;
      CHECK(std::isnan(value));
    } else {
      ++e4_finite;
      CHECK(std::isfinite(value));
      CHECK(!std::isinf(value));
    }
  }
  CHECK_EQ(e4_finite, 254);
  CHECK_EQ(e4_nan, 2);
  CHECK_EQ(fp8::decode_e4m3(0x00U), 0.0F);
  CHECK(std::signbit(fp8::decode_e4m3(0x80U)));
  CHECK(fp8::decode_e4m3(0x80U) == 0.0F);
  CHECK_EQ(fp8::decode_e4m3(0x01U), std::ldexp(1.0F, -9));
  CHECK_EQ(fp8::decode_e4m3(0x07U), 7.0F / 512.0F);
  CHECK_EQ(fp8::decode_e4m3(0x08U), 1.0F / 64.0F);
  CHECK_EQ(fp8::decode_e4m3(0x38U), 1.0F);
  CHECK_EQ(fp8::decode_e4m3(0x7EU), 448.0F);
  CHECK_EQ(fp8::decode_e4m3(0xFEU), -448.0F);
  CHECK(std::isnan(fp8::decode_e4m3(0x7FU)));
  CHECK(std::isnan(fp8::decode_e4m3(0xFFU)));
  CHECK(std::signbit(fp8::decode_e4m3(0xFFU)));

  int e5_finite = 0;
  int e5_infinity = 0;
  int e5_nan = 0;
  for (int code = 0; code < 256; ++code) {
    const auto byte = static_cast<std::uint8_t>(code);
    const float value = fp8::decode_e5m2(byte);
    if (fp8::is_e5m2_infinity_code(byte)) {
      ++e5_infinity;
      CHECK(std::isinf(value));
    } else if (fp8::is_e5m2_nan_code(byte)) {
      ++e5_nan;
      CHECK(std::isnan(value));
    } else {
      ++e5_finite;
      CHECK(std::isfinite(value));
    }
  }
  CHECK_EQ(e5_finite, 248);
  CHECK_EQ(e5_infinity, 2);
  CHECK_EQ(e5_nan, 6);
  CHECK_EQ(fp8::decode_e5m2(0x01U), std::ldexp(1.0F, -16));
  CHECK_EQ(fp8::decode_e5m2(0x03U), 3.0F / 65536.0F);
  CHECK_EQ(fp8::decode_e5m2(0x04U), 1.0F / 16384.0F);
  CHECK_EQ(fp8::decode_e5m2(0x3CU), 1.0F);
  CHECK_EQ(fp8::decode_e5m2(0x7BU), 57344.0F);
  CHECK_EQ(fp8::decode_e5m2(0x7CU),
           std::numeric_limits<float>::infinity());
  CHECK_EQ(fp8::decode_e5m2(0xFCU),
           -std::numeric_limits<float>::infinity());
  CHECK(std::isnan(fp8::decode_e5m2(0x7DU)));
  CHECK(std::isnan(fp8::decode_e5m2(0xFEU)));

  const fp8::Fp8Format formats[] = {fp8::Fp8Format::E4M3,
                                    fp8::Fp8Format::E5M2};
  for (fp8::Fp8Format format : formats) {
    for (int positive = 0; positive < 0x80; ++positive) {
      const auto positive_code = static_cast<std::uint8_t>(positive);
      const auto negative_code = static_cast<std::uint8_t>(positive | 0x80);
      const float positive_value = fp8::decode_fp8(format, positive_code);
      const float negative_value = fp8::decode_fp8(format, negative_code);
      if (std::isfinite(positive_value) || std::isinf(positive_value)) {
        CHECK(negative_value == -positive_value);
      } else {
        CHECK(std::isnan(negative_value));
        CHECK(std::signbit(negative_value));
      }
    }

    const std::vector<std::uint8_t> codes = finite_positive_codes(format);
    for (std::size_t i = 1; i < codes.size(); ++i) {
      CHECK(fp8::decode_fp8(format, codes[i]) >
            fp8::decode_fp8(format, codes[i - 1]));
    }
  }
}

void test_all_adjacent_round_to_nearest_even_ties() {
  const fp8::Fp8Format formats[] = {fp8::Fp8Format::E4M3,
                                    fp8::Fp8Format::E5M2};
  for (fp8::Fp8Format format : formats) {
    const int mantissa_bits = fp8_mantissa_bits(format);
    const std::uint32_t mantissa_mask =
        (std::uint32_t{1} << mantissa_bits) - 1U;
    const std::vector<std::uint8_t> codes = finite_positive_codes(format);

    for (std::size_t i = 1; i < codes.size(); ++i) {
      const std::uint8_t lower = codes[i - 1];
      const std::uint8_t upper = codes[i];
      const float lower_value = fp8::decode_fp8(format, lower);
      const float upper_value = fp8::decode_fp8(format, upper);
      const double tie =
          (static_cast<double>(lower_value) +
           static_cast<double>(upper_value)) *
          0.5;
      const float tie_float = static_cast<float>(tie);
      const std::uint8_t expected =
          ((static_cast<std::uint32_t>(lower) & mantissa_mask) & 1U) == 0U
              ? lower
              : upper;
      const std::uint8_t actual = fp8::encode_fp8(format, tie_float);
      CHECK_EQ(actual, expected);
      CHECK_EQ(fp8::encode_fp8(format, lower_value), lower);
      CHECK_EQ(fp8::encode_fp8(format, upper_value), upper);
    }
  }
}

void test_explicit_rounding_saturation_and_special_cases() {
  CHECK_EQ(fp8::encode_e4m3(0.0F), 0x00U);
  CHECK_EQ(fp8::encode_e4m3(-0.0F), 0x80U);
  const float negative_zero = -0.0F;
  CHECK(std::signbit(negative_zero));
  CHECK(same_float_bits(negative_zero,
                        fp8::decode_e4m3(0x80U)));
  CHECK_EQ(fp8::encode_e4m3(std::ldexp(1.0F, -9)), 0x01U);
  CHECK_EQ(fp8::encode_e4m3(std::ldexp(1.0F, -10)), 0x00U);
  CHECK_EQ(fp8::encode_e4m3(3.0F * std::ldexp(1.0F, -10)), 0x02U);
  CHECK_EQ(fp8::encode_e4m3(15.0F * std::ldexp(1.0F, -10)), 0x08U);
  CHECK_EQ(fp8::encode_e4m3(1.0625F), 0x38U);
  CHECK_EQ(fp8::encode_e4m3(1.1875F), 0x3AU);
  CHECK_EQ(fp8::encode_e4m3(432.0F), 0x7EU);
  CHECK_EQ(fp8::encode_e4m3(448.0F), 0x7EU);
  CHECK_EQ(fp8::encode_e4m3(464.0F), 0x7EU);

  fp8::EncodeResult result = fp8::encode_e4m3_checked(465.0F);
  CHECK_EQ(result.code, 0x7EU);
  CHECK(result.status == fp8::CodecStatus::OverflowSaturated);
  result = fp8::encode_e4m3_checked(100000.0F);
  CHECK_EQ(result.code, 0x7EU);
  CHECK(result.status == fp8::CodecStatus::OverflowSaturated);
  CHECK_EQ(fp8::encode_e4m3(-100000.0F), 0xFEU);
  CHECK_EQ(fp8::encode_e4m3(std::numeric_limits<float>::infinity()), 0x7EU);
  CHECK_EQ(fp8::encode_e4m3(-std::numeric_limits<float>::infinity()), 0xFEU);
  result = fp8::encode_e4m3_checked(std::numeric_limits<float>::quiet_NaN());
  CHECK_EQ(result.code, 0x7FU);
  CHECK(result.status == fp8::CodecStatus::NaN);
  CHECK_EQ(fp8::encode_e4m3(-std::numeric_limits<float>::quiet_NaN()), 0xFFU);

  CHECK_EQ(fp8::encode_e5m2(std::ldexp(1.0F, -16)), 0x01U);
  CHECK_EQ(fp8::encode_e5m2(std::ldexp(1.0F, -17)), 0x00U);
  CHECK_EQ(fp8::encode_e5m2(1.125F), 0x3CU);
  CHECK_EQ(fp8::encode_e5m2(1.375F), 0x3EU);
  CHECK_EQ(fp8::encode_e5m2(57344.0F), 0x7BU);
  CHECK_EQ(fp8::encode_e5m2(61440.0F), 0x7CU);
  result = fp8::encode_e5m2_checked(100000.0F);
  CHECK_EQ(result.code, 0x7CU);
  CHECK(result.status == fp8::CodecStatus::OverflowInfinity);
  CHECK_EQ(fp8::encode_e5m2(std::numeric_limits<float>::infinity()), 0x7CU);
  CHECK_EQ(fp8::encode_e5m2(-std::numeric_limits<float>::infinity()), 0xFCU);
  result = fp8::encode_e5m2_checked(
      std::numeric_limits<float>::quiet_NaN());
  CHECK_EQ(result.code, 0x7EU);
  CHECK(result.status == fp8::CodecStatus::NaN);
}

std::uint8_t brute_force_expected_code(fp8::Fp8Format format, float value) {
  const bool negative = std::signbit(value);
  const double target = static_cast<double>(std::fabs(value));
  const int mantissa_bits = fp8_mantissa_bits(format);
  const std::uint32_t mantissa_mask =
      (std::uint32_t{1} << mantissa_bits) - 1U;

  double best_distance = std::numeric_limits<double>::infinity();
  std::vector<std::uint8_t> tied_codes;

  for (int code = 0; code <= 0x7F; ++code) {
    const auto byte = static_cast<std::uint8_t>(code);
    const float decoded = fp8::decode_fp8(format, byte);
    double candidate_value = 0.0;
    if (std::isinf(decoded)) {
      candidate_value = std::ldexp(1.0, fp8_exponent_bias(format) + 1);
    } else if (std::isnan(decoded)) {
      continue;
    } else {
      candidate_value = static_cast<double>(decoded);
    }

    const double distance = std::fabs(target - candidate_value);
    if (distance < best_distance) {
      best_distance = distance;
      tied_codes.clear();
      tied_codes.push_back(byte);
    } else if (distance == best_distance) {
      tied_codes.push_back(byte);
    }
  }

  std::uint8_t chosen = tied_codes.front();
  for (std::uint8_t code : tied_codes) {
    const std::uint32_t mantissa =
        static_cast<std::uint32_t>(code) & mantissa_mask;
    if ((mantissa & 1U) == 0U) {
      chosen = code;
      break;
    }
  }

  return static_cast<std::uint8_t>(
      chosen | (negative ? 0x80U : 0x00U));
}

void test_encoder_against_brute_force_oracle() {
  std::uint32_t lcg_state = 0x9E3779B9U;
  auto next_random = [&]() -> std::uint32_t {
    lcg_state = lcg_state * 1664525U + 1013904223U;
    return lcg_state;
  };

  const fp8::Fp8Format formats[] = {fp8::Fp8Format::E4M3,
                                    fp8::Fp8Format::E5M2};
  for (int sample = 0; sample < 4000; ++sample) {
    const std::uint32_t sign = next_random() >> 31;
    // Keep the oracle's absolute-distance comparison numerically resolvable.
    // Extreme f32 overflow is covered by the explicit saturation tests.
    const std::uint32_t exponent = next_random() % 150U;
    const std::uint32_t fraction = next_random() & 0x007FFFFFU;
    const std::uint32_t bits =
        (sign << 31) | (exponent << 23) | fraction;
    float value = 0.0F;
    std::memcpy(&value, &bits, sizeof(value));
    if (!std::isfinite(value)) {
      continue;
    }

    for (fp8::Fp8Format format : formats) {
      const std::uint8_t expected =
          brute_force_expected_code(format, value);
      const std::uint8_t actual = fp8::encode_fp8(format, value);
      CHECK_EQ(actual, expected);
    }
  }
}

void test_ring_history_and_scale_formula() {
  fp8::AmaxHistoryRing ring(4);
  CHECK_EQ(ring.capacity(), 4U);
  CHECK_EQ(ring.size(), 0U);
  ring.push(1.0F);
  ring.push(2.0F);
  ring.push(3.0F);
  ring.push(4.0F);
  CHECK_EQ(ring.size(), 4U);
  CHECK_EQ(ring.head(), 0U);
  CHECK_EQ(ring.maximum(), 4.0F);
  CHECK_EQ(ring.most_recent(), 4.0F);

  ring.push(5.0F);
  CHECK_EQ(ring.slots()[0], 5.0F);
  CHECK_EQ(ring.head(), 1U);
  CHECK_EQ(ring.maximum(), 5.0F);
  CHECK_EQ(ring.most_recent(), 5.0F);
  ring.push(6.0F);
  ring.push(7.0F);
  ring.push(8.0F);
  CHECK_EQ(ring.head(), 0U);
  CHECK_EQ(ring.maximum(), 8.0F);
  CHECK_EQ(ring.most_recent(), 8.0F);
  CHECK_EQ(ring.slots()[0], 5.0F);
  CHECK_EQ(ring.slots()[3], 8.0F);

  fp8::ScalePolicy policy;
  policy.history_length = 4;
  policy.aggregation = fp8::AmaxAggregation::Max;
  fp8::TensorScaleState state(fp8::Fp8Format::E4M3, policy);
  CHECK_NEAR(state.scale(), 1.0F);
  state.observe_amax(10.0F);
  const fp8::ScaleUpdateResult update = state.update_scale();
  CHECK_NEAR(update.scale, 44.8F);
  CHECK_NEAR(state.scale(), 44.8F);
  CHECK_EQ(update.aggregated_amax, 10.0F);
  CHECK(!update.clamped);
  CHECK_EQ(state.update_count(), 1U);

  fp8::ScalePolicy margin_policy;
  margin_policy.history_length = 2;
  margin_policy.margin = 1;
  fp8::TensorScaleState margin_state(fp8::Fp8Format::E4M3, margin_policy);
  margin_state.observe_amax(10.0F);
  CHECK_NEAR(margin_state.update_scale().scale, 22.4F);

  fp8::ScalePolicy zero_policy;
  fp8::TensorScaleState zero_state(fp8::Fp8Format::E5M2, zero_policy);
  zero_state.observe_amax(0.0F);
  const fp8::ScaleUpdateResult zero_update = zero_state.update_scale();
  CHECK_NEAR(zero_update.scale, 1.0F);
  CHECK(zero_update.used_zero_amax_fallback);

  fp8::ScalePolicy clamp_policy;
  clamp_policy.min_scale = 10.0F;
  clamp_policy.max_scale = 100.0F;
  fp8::TensorScaleState clamp_state(fp8::Fp8Format::E4M3, clamp_policy);
  clamp_state.observe_amax(1.0F);
  const fp8::ScaleUpdateResult high_clamp = clamp_state.update_scale();
  CHECK_NEAR(high_clamp.scale, 100.0F);
  CHECK(high_clamp.clamped);
  clamp_state.mutable_history().clear();
  clamp_state.observe_amax(100000.0F);
  const fp8::ScaleUpdateResult low_clamp = clamp_state.update_scale();
  CHECK_NEAR(low_clamp.scale, 10.0F);
  CHECK(low_clamp.clamped);
}

void test_multi_step_sudden_amplitude_convergence() {
  fp8::ScalePolicy policy;
  policy.history_length = 4;
  policy.aggregation = fp8::AmaxAggregation::Max;

  fp8::DelayedScaleManager manager(policy);
  manager.register_tensor("forward", fp8::Fp8Format::E4M3);

  std::vector<float> scales;
  auto run_step = [&](float amplitude) {
    const std::array<float, 1> input{amplitude};
    std::array<std::uint8_t, 1> output{};
    const fp8::QuantizationStats stats = fp8::quantize_and_record(
        manager, "forward", input.data(), output.data(), input.size());
    const fp8::ScaleUpdateResult update =
        manager.update_scales("forward", static_cast<std::uint64_t>(scales.size()));
    scales.push_back(update.scale);
    CHECK_EQ(stats.recorded_amax, amplitude);
    return update.scale;
  };

  CHECK_NEAR(run_step(1.0F), 448.0F);
  CHECK_NEAR(run_step(1.0F), 448.0F);
  CHECK_NEAR(run_step(1.0F), 448.0F);
  CHECK_NEAR(run_step(10.0F), 44.8F);
  CHECK_NEAR(run_step(10.0F), 44.8F);
  CHECK_NEAR(run_step(10.0F), 44.8F);
  CHECK_NEAR(run_step(100.0F), 4.48F);
  CHECK_NEAR(run_step(100.0F), 4.48F);
  CHECK_NEAR(run_step(100.0F), 4.48F);
  CHECK_NEAR(run_step(100.0F), 4.48F);
  CHECK_NEAR(run_step(1.0F), 4.48F);
  CHECK_NEAR(run_step(1.0F), 4.48F);
  CHECK_NEAR(run_step(1.0F), 4.48F);
  CHECK_NEAR(run_step(1.0F), 448.0F);

  CHECK(manager.alerts().has_kind(fp8::AlertKind::Overflow));
  CHECK(manager.alerts().count_kind(fp8::AlertKind::Overflow) >= 2U);
  CHECK(!manager.alerts().has_kind(fp8::AlertKind::ZeroAmax));

  fp8::ScalePolicy recent_policy;
  recent_policy.history_length = 4;
  recent_policy.aggregation = fp8::AmaxAggregation::MostRecent;
  fp8::DelayedScaleManager recent_manager(recent_policy);
  recent_manager.register_tensor("gradient", fp8::Fp8Format::E5M2);
  auto run_recent = [&](float amplitude) {
    const std::array<float, 1> input{amplitude};
    std::array<std::uint8_t, 1> output{};
    fp8::quantize_and_record(recent_manager, "gradient", input.data(),
                             output.data(), input.size());
    return recent_manager.update_scales("gradient").scale;
  };
  CHECK_NEAR(run_recent(1.0F), 57344.0F);
  CHECK_NEAR(run_recent(10.0F), 5734.4F);
  CHECK_NEAR(run_recent(100.0F), 573.44F);
  CHECK_NEAR(run_recent(1.0F), 57344.0F);
}

void test_cross_rank_reduction_and_alerts() {
  fp8::RankAmaxGather gather(4);
  gather.submit(0, 1.0F);
  gather.submit(1, 10.0F);
  gather.submit(2, 5.0F);
  gather.submit(3, 100.0F);
  CHECK_NEAR(gather.global_max(), 100.0F);
  CHECK_NEAR(fp8::reduce_amax_max({3.0F, 7.0F, 2.0F}), 7.0F);

  fp8::ScalePolicy policy;
  policy.history_length = 2;
  fp8::DelayedScaleManager rank0_manager(policy);
  fp8::DelayedScaleManager rank1_manager(policy);
  rank0_manager.register_tensor("gradient", fp8::Fp8Format::E4M3);
  rank1_manager.register_tensor("gradient", fp8::Fp8Format::E4M3);

  const std::array<float, 2> rank0_input{1.0F, 2.0F};
  const std::array<float, 2> rank1_input{10.0F, 20.0F};
  std::array<std::uint8_t, 2> rank0_output{};
  std::array<std::uint8_t, 2> rank1_output{};

  const fp8::QuantizationStats rank0_stats = fp8::quantize_fp8(
      fp8::Fp8Format::E4M3, rank0_manager.tensor("gradient").scale(),
      rank0_input.data(), rank0_output.data(), rank0_input.size());
  const fp8::QuantizationStats rank1_stats = fp8::quantize_fp8(
      fp8::Fp8Format::E4M3, rank1_manager.tensor("gradient").scale(),
      rank1_input.data(), rank1_output.data(), rank1_input.size());

  const float local_amaxes[2] = {rank0_stats.local_amax,
                                rank1_stats.local_amax};
  const float global_amax = fp8::reduce_amax_max(local_amaxes, 2);
  CHECK_NEAR(global_amax, 20.0F);

  rank0_manager.tensor("gradient").observe_amax(global_amax);
  rank1_manager.tensor("gradient").observe_amax(global_amax);
  const fp8::ScaleUpdateResult rank0_update =
      rank0_manager.update_scales("gradient", 1);
  const fp8::ScaleUpdateResult rank1_update =
      rank1_manager.update_scales("gradient", 1);
  CHECK_NEAR(rank0_update.scale, 22.4F);
  CHECK_NEAR(rank1_update.scale, 22.4F);
  CHECK(same_float_bits(rank0_manager.tensor("gradient").scale(),
                        rank1_manager.tensor("gradient").scale()));

  fp8::FunctionAmaxReducer simulated_all_reduce(
      [](float local_amax) { return std::max(local_amax, 42.0F); });
  fp8::DelayedScaleManager reducer_manager(policy);
  reducer_manager.register_tensor("reduced", fp8::Fp8Format::E4M3);
  const std::array<float, 2> reducer_input{1.0F, 2.0F};
  std::array<std::uint8_t, 2> reducer_output{};
  const fp8::QuantizationStats reducer_stats = fp8::quantize_and_record(
      reducer_manager, "reduced", reducer_input.data(),
      reducer_output.data(), reducer_input.size(), &simulated_all_reduce,
      2, 7);
  CHECK_NEAR(reducer_stats.local_amax, 2.0F);
  CHECK_NEAR(reducer_stats.recorded_amax, 42.0F);
  CHECK_NEAR(reducer_manager.tensor("reduced").history().most_recent(),
            42.0F);

  fp8::AlertSink sink;
  const std::array<float, 2> tiny_input{std::ldexp(1.0F, -20),
                                       std::ldexp(1.0F, -10)};
  std::array<std::uint8_t, 2> tiny_output{};
  const fp8::QuantizationStats underflow_stats = fp8::quantize_fp8(
      fp8::Fp8Format::E4M3, 1.0F, tiny_input.data(), tiny_output.data(),
      tiny_input.size(), &sink, 0, "tiny", 1);
  CHECK_EQ(underflow_stats.zero_outputs, 2U);
  CHECK(underflow_stats.underflow_alert);
  CHECK(sink.has_kind(fp8::AlertKind::Underflow));
  CHECK_EQ(tiny_output[0], 0x00U);
  CHECK_EQ(tiny_output[1], 0x00U);

  fp8::AlertSink e5_underflow_sink;
  const std::array<float, 2> e5_tiny_input{std::ldexp(1.0F, -18),
                                          std::ldexp(1.0F, -17)};
  std::array<std::uint8_t, 2> e5_tiny_output{};
  const fp8::QuantizationStats e5_underflow_stats = fp8::quantize_fp8(
      fp8::Fp8Format::E5M2, 1.0F, e5_tiny_input.data(),
      e5_tiny_output.data(), e5_tiny_input.size(), &e5_underflow_sink, 1,
      "gradient-tiny", 4);
  CHECK_EQ(e5_underflow_stats.zero_outputs, 2U);
  CHECK(e5_underflow_stats.underflow_alert);
  CHECK(e5_underflow_sink.has_kind(fp8::AlertKind::Underflow));

  sink.clear();
  const std::array<float, 1> huge_input{100000.0F};
  std::array<std::uint8_t, 1> huge_output{};
  const fp8::QuantizationStats overflow_stats = fp8::quantize_fp8(
      fp8::Fp8Format::E5M2, 1.0F, huge_input.data(), huge_output.data(),
      huge_input.size(), &sink, 1, "huge", 2);
  CHECK_EQ(huge_output[0], 0x7CU);
  CHECK_EQ(overflow_stats.overflow_outputs, 1U);
  CHECK(overflow_stats.overflow_alert);
  CHECK(sink.has_kind(fp8::AlertKind::Overflow));
  CHECK_EQ(sink.alerts().size(), 1U);
  CHECK_EQ(sink.alerts().front().count, 1U);

  sink.clear();
  const std::array<float, 1> nan_input{
      std::numeric_limits<float>::quiet_NaN()};
  std::array<std::uint8_t, 1> nan_output{};
  const fp8::QuantizationStats nan_stats = fp8::quantize_fp8(
      fp8::Fp8Format::E4M3, 1.0F, nan_input.data(), nan_output.data(),
      nan_input.size(), &sink, 0, "nan", 3);
  CHECK_EQ(nan_output[0], 0x7FU);
  CHECK_EQ(nan_stats.nan_outputs, 1U);
  CHECK(sink.has_kind(fp8::AlertKind::NonFinite));
}

void test_manager_zero_and_clamp_alerts() {
  fp8::DelayedScaleManager manager;
  manager.register_tensor("zero", fp8::Fp8Format::E4M3);
  const fp8::ScaleUpdateResult zero_update =
      manager.update_scales("zero", 0);
  CHECK_NEAR(zero_update.scale, 1.0F);
  CHECK(zero_update.used_zero_amax_fallback);
  CHECK(manager.alerts().has_kind(fp8::AlertKind::ZeroAmax));

  fp8::ScalePolicy clamp_policy;
  clamp_policy.min_scale = 10.0F;
  clamp_policy.max_scale = 100.0F;
  fp8::DelayedScaleManager clamped_manager(clamp_policy);
  clamped_manager.register_tensor("clamped", fp8::Fp8Format::E5M2);
  clamped_manager.tensor("clamped").observe_amax(1.0F);
  const fp8::ScaleUpdateResult clamp_update =
      clamped_manager.update_scales("clamped", 1);
  CHECK_NEAR(clamp_update.scale, 100.0F);
  CHECK(clamp_update.clamped);
  CHECK(clamped_manager.alerts().has_kind(fp8::AlertKind::ScaleClamped));

  bool handler_called = false;
  fp8::AlertSink sink;
  sink.set_handler([&](const fp8::Alert&) { handler_called = true; });
  sink.emit(fp8::Alert{});
  CHECK(handler_called);
}

}  // namespace

int main() {
  test_exhaustive_byte_round_trip();
  test_format_special_values_and_ranges();
  test_all_adjacent_round_to_nearest_even_ties();
  test_explicit_rounding_saturation_and_special_cases();
  test_encoder_against_brute_force_oracle();
  test_ring_history_and_scale_formula();
  test_multi_step_sudden_amplitude_convergence();
  test_cross_rank_reduction_and_alerts();
  test_manager_zero_and_clamp_alerts();

  std::cout << "FP8 engine checks: " << g_checks << " passed checks, "
            << g_failures << " failures\n";
  if (g_failures != 0) {
    return 1;
  }
  std::cout << "All FP8 engine tests passed.\n";
  return 0;
}
