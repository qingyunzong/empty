#pragma once

#include "fp8/fp8_codec.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace fp8 {

enum class AmaxAggregation : std::uint8_t {
  Max,
  MostRecent,
};

enum class AlertKind : std::uint8_t {
  ZeroAmax,
  ScaleClamped,
  Overflow,
  Underflow,
  NonFinite,
};

struct ScalePolicy {
  std::size_t history_length = 8;
  AmaxAggregation aggregation = AmaxAggregation::Max;
  int margin = 0;
  float initial_scale = 1.0F;
  float min_scale = std::numeric_limits<float>::denorm_min();
  float max_scale = std::numeric_limits<float>::max();
  float zero_amax_scale = 1.0F;
};

struct ScaleUpdateResult {
  float scale = 1.0F;
  float aggregated_amax = 0.0F;
  bool used_zero_amax_fallback = false;
  bool clamped = false;
};

struct Alert {
  AlertKind kind = AlertKind::Overflow;
  std::string tensor;
  std::uint64_t step = 0;
  int rank = 0;
  float scale = 0.0F;
  float amax = 0.0F;
  std::uint64_t count = 0;
  double ratio = 0.0;
  std::string message;
};

class AlertSink {
 public:
  void emit(Alert alert);
  const std::vector<Alert>& alerts() const noexcept;
  void clear() noexcept;
  void set_handler(std::function<void(const Alert&)> handler);
  bool has_kind(AlertKind kind) const noexcept;
  std::size_t count_kind(AlertKind kind) const noexcept;

 private:
  std::vector<Alert> alerts_;
  std::function<void(const Alert&)> handler_;
};

struct QuantizationStats {
  std::size_t element_count = 0;
  float local_amax = 0.0F;
  float recorded_amax = 0.0F;
  float scale_used = 0.0F;
  float scaled_amax = 0.0F;
  std::uint64_t zero_outputs = 0;
  std::uint64_t subnormal_outputs = 0;
  std::uint64_t overflow_outputs = 0;
  std::uint64_t above_max_count = 0;
  std::uint64_t nan_outputs = 0;
  bool overflow_alert = false;
  bool underflow_alert = false;
};

class AmaxHistoryRing {
 public:
  explicit AmaxHistoryRing(std::size_t capacity);

  void push(float amax) noexcept;
  float aggregate(AmaxAggregation strategy) const noexcept;
  float maximum() const noexcept;
  float most_recent() const noexcept;
  void clear(float fill = 0.0F) noexcept;

  std::size_t capacity() const noexcept;
  std::size_t size() const noexcept;
  std::size_t head() const noexcept;
  const std::vector<float>& slots() const noexcept;

 private:
  std::vector<float> slots_;
  std::size_t head_ = 0;
  std::size_t count_ = 0;
};

class TensorScaleState {
 public:
  TensorScaleState(Fp8Format format, ScalePolicy policy);

  Fp8Format format() const noexcept;
  const ScalePolicy& policy() const noexcept;
  float scale() const noexcept;
  void set_scale(float scale) noexcept;

  const AmaxHistoryRing& history() const noexcept;
  AmaxHistoryRing& mutable_history() noexcept;
  float observe_amax(float amax) noexcept;
  ScaleUpdateResult update_scale();
  std::uint64_t update_count() const noexcept;

 private:
  Fp8Format format_;
  ScalePolicy policy_;
  AmaxHistoryRing history_;
  std::atomic<float> scale_;
  std::uint64_t update_count_ = 0;
};

class DelayedScaleManager {
 public:
  explicit DelayedScaleManager(ScalePolicy default_policy = {});

  TensorScaleState& register_tensor(std::string tensor_id,
                                    Fp8Format format);
  TensorScaleState& register_tensor(std::string tensor_id,
                                    Fp8Format format,
                                    ScalePolicy policy);

  TensorScaleState& tensor(const std::string& tensor_id);
  const TensorScaleState& tensor(const std::string& tensor_id) const;
  bool has_tensor(const std::string& tensor_id) const noexcept;
  std::vector<std::string> tensor_ids() const;

  ScaleUpdateResult update_scales(const std::string& tensor_id,
                                  std::uint64_t step = 0);
  void update_all_scales();

  AlertSink& alerts() noexcept;
  const AlertSink& alerts() const noexcept;
  void set_alert_handler(std::function<void(const Alert&)> handler);

 private:
  ScalePolicy default_policy_;
  AlertSink alerts_;
  std::vector<std::string> tensor_order_;
  std::vector<std::unique_ptr<TensorScaleState>> states_;
};

class IAmaxReducer {
 public:
  virtual ~IAmaxReducer() = default;
  virtual float all_reduce_max(float local_amax) = 0;
};

float reduce_amax_max(const float* values, std::size_t count) noexcept;
float reduce_amax_max(std::initializer_list<float> values) noexcept;

class FunctionAmaxReducer final : public IAmaxReducer {
 public:
  explicit FunctionAmaxReducer(std::function<float(float)> reducer);
  float all_reduce_max(float local_amax) override;

 private:
  std::function<float(float)> reducer_;
};

class RankAmaxGather {
 public:
  explicit RankAmaxGather(int world_size);
  void submit(int rank, float local_amax);
  float global_max() const noexcept;

 private:
  int world_size_;
  std::vector<float> local_amaxes_;
};

QuantizationStats quantize_fp8(Fp8Format format,
                               float scale,
                               const float* input,
                               std::uint8_t* output,
                               std::size_t count,
                               AlertSink* alerts = nullptr,
                               int rank = 0,
                               const std::string& tensor_name = {},
                               std::uint64_t step = 0);

QuantizationStats quantize_and_record(DelayedScaleManager& manager,
                                      const std::string& tensor_id,
                                      const float* input,
                                      std::uint8_t* output,
                                      std::size_t count,
                                      IAmaxReducer* reducer = nullptr,
                                      int rank = 0,
                                      std::uint64_t step = 0);

}  // namespace fp8
