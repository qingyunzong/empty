#pragma once

#include <cstdint>

namespace ddsketch {

// Logarithmic bucket mapping:
//   gamma = (1 + alpha) / (1 - alpha)
//   bucket index  k = ceil(log_gamma(x))
//   representative v(k) = 2 * gamma^k / (gamma + 1)
// Every representative lies within relative error alpha of any sample in
// its bucket, so every quantile answer has relative error at most alpha.
class LogMapping {
public:
    // alpha: guaranteed relative error bound, requires 0 < alpha < 1.
    // min_indexable: samples with |x| below this threshold go to the zero
    // bucket; defaults to the smallest positive normal double.
    explicit LogMapping(double alpha,
                        double min_indexable = kDefaultMinIndexable);

    static constexpr double kDefaultMinIndexable = 2.2250738585072014e-308;

    double alpha() const noexcept { return alpha_; }
    double gamma() const noexcept { return gamma_; }
    double min_indexable() const noexcept { return min_indexable_; }

    bool is_indexable(double value) const noexcept;

    // Bucket index for an indexable positive value.
    int index(double value) const;

    // Representative value of a bucket.
    double value(int bucket_index) const;

    // True when two mappings have the same precision and zero threshold.
    bool compatible_with(const LogMapping& other) const noexcept;

private:
    double alpha_;
    double gamma_;
    double log_gamma_;
    double min_indexable_;
    int min_index_;
    int max_index_;
};

}  // namespace ddsketch
