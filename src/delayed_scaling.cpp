#include "fp8/delayed_scaling.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace fp8 {
namespace {

float clamp_scale(float scale, const ScalePolicy& policy) noexcept {
  float lower = policy.min_scale;
  float upper = policy.max_scale;
  if (lower > upper) {
    std::swap(lower, upper);
  }
  if (std::isnan(scale)) {
    return policy.zero_amax_scale;
  }
  if (scale < lower) {
    return lower;
  }
  if (scale > upper) {
    return upper;
  }
  return scale;
}

void emit_alert(AlertSink* sink, Alert alert) {
  if (sink != nullptr) {
    sink->emit(std::move(alert));
  }
}

}  // namespace

void AlertSink::emit(Alert alert) {
  alerts_.push_back(std::move(alert));
  if (handler_) {
    handler_(alerts_.back());
  }
}

const std::vector<Alert>& AlertSink::alerts() const noexcept {
  return alerts_;
}

void AlertSink::clear() noexcept {
  alerts_.clear();
}

void AlertSink::set_handler(std::function<void(const Alert&)> handler) {
  handler_ = std::move(handler);
}

bool AlertSink::has_kind(AlertKind kind) const noexcept {
  for (const Alert& alert : alerts_) {
    if (alert.kind == kind) {
      return true;
    }
  }
  return false;
}

std::size_t AlertSink::count_kind(AlertKind kind) const noexcept {
  std::size_t count = 0;
  for (const Alert& alert : alerts_) {
    if (alert.kind == kind) {
      ++count;
    }
  }
  return count;
}

AmaxHistoryRing::AmaxHistoryRing(std::size_t capacity)
    : slots_(capacity == 0U ? 1U : capacity, 0.0F) {}

void AmaxHistoryRing::push(float amax) noexcept {
  slots_[head_] = amax;
  head_ = (head_ + 1U) % slots_.size();
  if (count_ < slots_.size()) {
    ++count_;
  }
}

float AmaxHistoryRing::maximum() const noexcept {
  float result = 0.0F;
  for (float value : slots_) {
    if (value > result) {
      result = value;
    }
  }
  return result;
}

float AmaxHistoryRing::most_recent() const noexcept {
  if (count_ == 0U) {
    return 0.0F;
  }
  const std::size_t latest_index =
      (head_ + slots_.size() - 1U) % slots_.size();
  return slots_[latest_index];
}

float AmaxHistoryRing::aggregate(AmaxAggregation strategy) const noexcept {
  return strategy == AmaxAggregation::Max ? maximum() : most_recent();
}

void AmaxHistoryRing::clear(float fill) noexcept {
  std::fill(slots_.begin(), slots_.end(), fill);
  head_ = 0;
  count_ = 0;
}

std::size_t AmaxHistoryRing::capacity() const noexcept {
  return slots_.size();
}

std::size_t AmaxHistoryRing::size() const noexcept {
  return count_;
}

std::size_t AmaxHistoryRing::head() const noexcept {
  return head_;
}

const std::vector<float>& AmaxHistoryRing::slots() const noexcept {
  return slots_;
}

TensorScaleState::TensorScaleState(Fp8Format format, ScalePolicy policy)
    : format_(format),
      policy_(std::move(policy)),
      history_(policy_.history_length),
      scale_(policy_.initial_scale) {}

Fp8Format TensorScaleState::format() const noexcept {
  return format_;
}

const ScalePolicy& TensorScaleState::policy() const noexcept {
  return policy_;
}

float TensorScaleState::scale() const noexcept {
  return scale_.load(std::memory_order_acquire);
}

void TensorScaleState::set_scale(float scale) noexcept {
  scale_.store(scale, std::memory_order_release);
}

const AmaxHistoryRing& TensorScaleState::history() const noexcept {
  return history_;
}

AmaxHistoryRing& TensorScaleState::mutable_history() noexcept {
  return history_;
}

float TensorScaleState::observe_amax(float amax) noexcept {
  history_.push(amax);
  return amax;
}

ScaleUpdateResult TensorScaleState::update_scale() {
  ScaleUpdateResult result;
  result.aggregated_amax = history_.aggregate(policy_.aggregation);

  if (!(result.aggregated_amax > 0.0F) ||
      !std::isfinite(result.aggregated_amax)) {
    result.scale = clamp_scale(policy_.zero_amax_scale, policy_);
    result.used_zero_amax_fallback = true;
  } else {
    const double denominator = std::ldexp(
        static_cast<double>(result.aggregated_amax), policy_.margin);
    double raw_scale =
        static_cast<double>(fp8_max_finite(format_)) / denominator;

    const double lower = static_cast<double>(
        std::min(policy_.min_scale, policy_.max_scale));
    const double upper = static_cast<double>(
        std::max(policy_.min_scale, policy_.max_scale));

    if (std::isnan(raw_scale)) {
      raw_scale = static_cast<double>(policy_.zero_amax_scale);
      result.clamped = true;
    } else if (raw_scale < lower) {
      raw_scale = lower;
      result.clamped = true;
    } else if (raw_scale > upper) {
      raw_scale = upper;
      result.clamped = true;
    }

    result.scale = clamp_scale(static_cast<float>(raw_scale), policy_);
  }

  scale_.store(result.scale, std::memory_order_release);
  ++update_count_;
  return result;
}

std::uint64_t TensorScaleState::update_count() const noexcept {
  return update_count_;
}

DelayedScaleManager::DelayedScaleManager(ScalePolicy default_policy)
    : default_policy_(std::move(default_policy)) {}

TensorScaleState& DelayedScaleManager::register_tensor(
    std::string tensor_id, Fp8Format format) {
  return register_tensor(std::move(tensor_id), format, default_policy_);
}

TensorScaleState& DelayedScaleManager::register_tensor(
    std::string tensor_id, Fp8Format format, ScalePolicy policy) {
  auto state = std::make_unique<TensorScaleState>(format, std::move(policy));
  TensorScaleState& reference = *state;
  tensor_order_.push_back(std::move(tensor_id));
  states_.push_back(std::move(state));
  return reference;
}

TensorScaleState& DelayedScaleManager::tensor(const std::string& tensor_id) {
  const DelayedScaleManager& self = *this;
  return const_cast<TensorScaleState&>(self.tensor(tensor_id));
}

const TensorScaleState& DelayedScaleManager::tensor(
    const std::string& tensor_id) const {
  for (std::size_t i = 0; i < tensor_order_.size(); ++i) {
    if (tensor_order_[i] == tensor_id) {
      return *states_[i];
    }
  }
  throw std::out_of_range("unknown FP8 tensor id: " + tensor_id);
}

bool DelayedScaleManager::has_tensor(const std::string& tensor_id) const
    noexcept {
  for (const std::string& id : tensor_order_) {
    if (id == tensor_id) {
      return true;
    }
  }
  return false;
}

std::vector<std::string> DelayedScaleManager::tensor_ids() const {
  return tensor_order_;
}

ScaleUpdateResult DelayedScaleManager::update_scales(
    const std::string& tensor_id, std::uint64_t step) {
  TensorScaleState& state = tensor(tensor_id);
  const ScaleUpdateResult result = state.update_scale();

  if (result.used_zero_amax_fallback) {
    Alert alert;
    alert.kind = AlertKind::ZeroAmax;
    alert.tensor = tensor_id;
    alert.step = step;
    alert.scale = result.scale;
    alert.amax = result.aggregated_amax;
    alert.message = "amax history is zero or non-finite; using fallback scale";
    alerts_.emit(std::move(alert));
  }

  if (result.clamped) {
    Alert alert;
    alert.kind = AlertKind::ScaleClamped;
    alert.tensor = tensor_id;
    alert.step = step;
    alert.scale = result.scale;
    alert.amax = result.aggregated_amax;
    alert.message = "computed scale was outside configured bounds";
    alerts_.emit(std::move(alert));
  }

  return result;
}

void DelayedScaleManager::update_all_scales() {
  for (const std::string& id : tensor_order_) {
    update_scales(id);
  }
}

AlertSink& DelayedScaleManager::alerts() noexcept {
  return alerts_;
}

const AlertSink& DelayedScaleManager::alerts() const noexcept {
  return alerts_;
}

void DelayedScaleManager::set_alert_handler(
    std::function<void(const Alert&)> handler) {
  alerts_.set_handler(std::move(handler));
}

float reduce_amax_max(const float* values, std::size_t count) noexcept {
  float global_amax = 0.0F;
  for (std::size_t i = 0; i < count; ++i) {
    const float magnitude = std::fabs(values[i]);
    if (magnitude > global_amax) {
      global_amax = magnitude;
    }
  }
  return global_amax;
}

float reduce_amax_max(std::initializer_list<float> values) noexcept {
  return reduce_amax_max(values.begin(), values.size());
}

FunctionAmaxReducer::FunctionAmaxReducer(
    std::function<float(float)> reducer)
    : reducer_(std::move(reducer)) {}

float FunctionAmaxReducer::all_reduce_max(float local_amax) {
  return reducer_(local_amax);
}

RankAmaxGather::RankAmaxGather(int world_size)
    : world_size_(world_size > 0 ? world_size : 1),
      local_amaxes_(static_cast<std::size_t>(world_size_), 0.0F) {}

void RankAmaxGather::submit(int rank, float local_amax) {
  if (rank >= 0 && rank < world_size_) {
    local_amaxes_[static_cast<std::size_t>(rank)] = local_amax;
  }
}

float RankAmaxGather::global_max() const noexcept {
  return reduce_amax_max(local_amaxes_.data(), local_amaxes_.size());
}

QuantizationStats quantize_fp8(Fp8Format format,
                               float scale,
                               const float* input,
                               std::uint8_t* output,
                               std::size_t count,
                               AlertSink* alerts,
                               int rank,
                               const std::string& tensor_name,
                               std::uint64_t step) {
  QuantizationStats stats;
  stats.element_count = count;
  stats.scale_used = scale;

  const float format_max = fp8_max_finite(format);

  for (std::size_t i = 0; i < count; ++i) {
    const float input_value = input[i];
    const float input_magnitude = std::fabs(input_value);
    if (input_magnitude > stats.local_amax) {
      stats.local_amax = input_magnitude;
    }

    const float scaled_value = input_value * scale;
    const float scaled_magnitude = std::fabs(scaled_value);
    if (scaled_magnitude > stats.scaled_amax) {
      stats.scaled_amax = scaled_magnitude;
    }
    if (scaled_magnitude > format_max) {
      ++stats.above_max_count;
    }

    const EncodeResult encoded =
        encode_fp8_checked(format, scaled_value);
    output[i] = encoded.code;

    if (encoded.status == CodecStatus::NaN) {
      ++stats.nan_outputs;
    } else if (encoded.status == CodecStatus::OverflowSaturated ||
               encoded.status == CodecStatus::OverflowInfinity) {
      ++stats.overflow_outputs;
    }

    if (input_value != 0.0F && (encoded.code & 0x7FU) == 0U) {
      ++stats.zero_outputs;
    }
    if (is_fp8_subnormal_code(format, encoded.code)) {
      ++stats.subnormal_outputs;
    }
  }

  stats.overflow_alert =
      stats.overflow_outputs > 0U || stats.above_max_count > 0U;
  stats.underflow_alert = stats.zero_outputs > 0U;

  if (alerts != nullptr) {
    if (stats.nan_outputs > 0U) {
      Alert alert;
      alert.kind = AlertKind::NonFinite;
      alert.tensor = tensor_name;
      alert.step = step;
      alert.rank = rank;
      alert.scale = scale;
      alert.amax = stats.local_amax;
      alert.count = stats.nan_outputs;
      alert.ratio = static_cast<double>(stats.nan_outputs) /
                    static_cast<double>(count == 0U ? 1U : count);
      alert.message = "FP8 quantization produced NaN codes";
      emit_alert(alerts, std::move(alert));
    }

    if (stats.overflow_alert) {
      Alert alert;
      alert.kind = AlertKind::Overflow;
      alert.tensor = tensor_name;
      alert.step = step;
      alert.rank = rank;
      alert.scale = scale;
      alert.amax = stats.local_amax;
      alert.count = stats.above_max_count;
      alert.ratio = static_cast<double>(
                        stats.above_max_count) /
                    static_cast<double>(count == 0U ? 1U : count);
      alert.message = "FP8 quantization encountered overflow/saturation";
      emit_alert(alerts, std::move(alert));
    }

    if (stats.underflow_alert) {
      Alert alert;
      alert.kind = AlertKind::Underflow;
      alert.tensor = tensor_name;
      alert.step = step;
      alert.rank = rank;
      alert.scale = scale;
      alert.amax = stats.local_amax;
      alert.count = stats.zero_outputs;
      alert.ratio = static_cast<double>(stats.zero_outputs) /
                    static_cast<double>(count == 0U ? 1U : count);
      alert.message = "Non-zero gradients rounded to signed zero";
      emit_alert(alerts, std::move(alert));
    }
  }

  return stats;
}

QuantizationStats quantize_and_record(DelayedScaleManager& manager,
                                      const std::string& tensor_id,
                                      const float* input,
                                      std::uint8_t* output,
                                      std::size_t count,
                                      IAmaxReducer* reducer,
                                      int rank,
                                      std::uint64_t step) {
  TensorScaleState& state = manager.tensor(tensor_id);
  QuantizationStats stats = quantize_fp8(
      state.format(), state.scale(), input, output, count,
      &manager.alerts(), rank, tensor_id, step);

  float recorded_amax = stats.local_amax;
  if (reducer != nullptr) {
    recorded_amax = reducer->all_reduce_max(recorded_amax);
  }
  stats.recorded_amax = recorded_amax;
  state.observe_amax(recorded_amax);
  return stats;
}

}  // namespace fp8
