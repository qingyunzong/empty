#include "flash_decoding/flash_decoding.h"

namespace flash_decoding {

const char* version() noexcept {
  return "1.0.0";
}

template void flash_decoding<float>(
    const PagedKvCache<float>& cache, const float* queries,
    const Request* requests, std::size_t batch_size,
    const FlashDecodingConfig& config, float* output, double* lse_out);

template void flash_decoding<double>(
    const PagedKvCache<double>& cache, const double* queries,
    const Request* requests, std::size_t batch_size,
    const FlashDecodingConfig& config, double* output, double* lse_out);

}  // namespace flash_decoding
