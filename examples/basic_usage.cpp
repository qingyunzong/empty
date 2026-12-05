#include "fp8/fp8.hpp"

#include <cstdint>
#include <iostream>
#include <vector>

int main() {
  fp8::ScalePolicy policy;
  policy.history_length = 8;
  policy.aggregation = fp8::AmaxAggregation::Max;
  policy.margin = 0;

  fp8::DelayedScaleManager manager(policy);
  manager.register_tensor("activation", fp8::Fp8Format::E4M3);

  const std::vector<float> input = {0.25F, 1.5F, -3.0F, 0.001953125F};
  std::vector<std::uint8_t> output(input.size(), 0);

  const fp8::QuantizationStats stats = fp8::quantize_and_record(
      manager, "activation", input.data(), output.data(), input.size());
  const fp8::ScaleUpdateResult next_scale =
      manager.update_scales("activation", 0);

  std::cout << "local_amax=" << stats.local_amax
            << " next_scale=" << next_scale.scale << '\n';
  for (std::size_t i = 0; i < output.size(); ++i) {
    std::cout << "code=0x" << std::hex
              << static_cast<unsigned int>(output[i]) << std::dec
              << " decoded=" << fp8::decode_e4m3(output[i]) << '\n';
  }

  for (const fp8::Alert& alert : manager.alerts().alerts()) {
    std::cout << "alert kind=" << static_cast<int>(alert.kind)
              << " count=" << alert.count << '\n';
  }
  return 0;
}
