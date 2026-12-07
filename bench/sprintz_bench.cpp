#include <sprintz/sprintz.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <random>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

double elapsed_seconds(Clock::time_point begin, Clock::time_point end) {
    return std::chrono::duration<double>(end - begin).count();
}

template <class T>
std::vector<T> make_benchmark_input(int pattern, std::size_t count) {
    std::vector<T> values(count);
    if (pattern == 0) {
        const double amplitude = sizeof(T) == 2 ? 28000.0 : 1000000000.0;
        const double period = sizeof(T) == 2 ? 64.0 : 256.0;
        for (std::size_t i = 0; i < count; ++i) {
            values[i] = static_cast<T>(std::llround(
                amplitude * std::sin(2.0 * std::acos(-1.0) * static_cast<double>(i) / period)));
        }
    } else if (pattern == 1) {
        const T value = static_cast<T>(sizeof(T) == 2 ? 12345 : -123456789);
        std::fill(values.begin(), values.end(), value);
    } else {
        std::mt19937_64 random(0x5151);
        std::uniform_int_distribution<std::int64_t> distribution(
            std::numeric_limits<T>::min(), std::numeric_limits<T>::max());
        for (T& value : values) {
            value = static_cast<T>(distribution(random));
        }
    }
    return values;
}

template <class T>
void run_benchmark(const char* label, int pattern, std::size_t count,
                   sprintz::PredictorKind predictor) {
    const std::vector<T> input = make_benchmark_input<T>(pattern, count);
    sprintz::Options options;
    options.predictor = predictor;
    options.checkpoint_microblocks = 16;

    const std::vector<std::uint8_t> packet = sprintz::encode<T>(input, options);
    const std::vector<T> decoded = sprintz::decode<T>(packet);
    if (decoded != input) {
        std::printf("%s: roundtrip verification failed\n", label);
        std::exit(1);
    }

    constexpr int encode_iterations = 5;
    constexpr int decode_iterations = 10;
    double encode_seconds = 0.0;
    double decode_seconds = 0.0;
    std::vector<std::uint8_t> repeated_packet;

    for (int iteration = 0; iteration < encode_iterations; ++iteration) {
        const auto begin = Clock::now();
        repeated_packet = sprintz::encode<T>(input, options);
        encode_seconds += elapsed_seconds(begin, Clock::now());
    }
    for (int iteration = 0; iteration < decode_iterations; ++iteration) {
        const auto begin = Clock::now();
        const std::vector<T> repeated_decoded = sprintz::decode<T>(repeated_packet);
        decode_seconds += elapsed_seconds(begin, Clock::now());
        if (repeated_decoded.size() != input.size()) {
            std::printf("%s: decode size mismatch\n", label);
            std::exit(1);
        }
    }

    constexpr std::size_t slice_count = 2000;
    double slice_seconds = 0.0;
    std::mt19937_64 slice_random(77);
    std::uniform_int_distribution<std::size_t> offset_distribution(0, count);
    std::uniform_int_distribution<std::size_t> length_distribution(1, 256);
    for (std::size_t i = 0; i < slice_count; ++i) {
        const std::size_t begin = offset_distribution(slice_random);
        const std::size_t end = std::min(count, begin + length_distribution(slice_random));
        const auto begin_time = Clock::now();
        const std::vector<T> slice =
            sprintz::decode_range<T>(repeated_packet, begin, end);
        slice_seconds += elapsed_seconds(begin_time, Clock::now());
        if (slice.size() != end - begin) {
            std::printf("%s: slice size mismatch\n", label);
            std::exit(1);
        }
    }

    const double raw_bytes = static_cast<double>(input.size()) * sizeof(T);
    const double encode_mbps = raw_bytes * encode_iterations / encode_seconds / 1.0e6;
    const double decode_mbps = raw_bytes * decode_iterations / decode_seconds / 1.0e6;
    const double slice_rows_per_second =
        static_cast<double>(slice_count) / slice_seconds;
    std::printf("%-18s rows=%8zu packet=%10zu ratio=%6.2fx enc=%8.1f MB/s "
                "dec=%8.1f MB/s slices=%9.0f calls/s\n",
                label, count, repeated_packet.size(),
                raw_bytes / static_cast<double>(repeated_packet.size()),
                encode_mbps, decode_mbps, slice_rows_per_second);
}

}  // namespace

int main() {
    constexpr std::size_t count = 1'000'000;
    run_benchmark<std::int16_t>("i16-sine-fire", 0, count, sprintz::PredictorKind::Fire);
    run_benchmark<std::int16_t>("i16-constant", 1, count, sprintz::PredictorKind::Fire);
    run_benchmark<std::int16_t>("i16-noise-delta", 2, count, sprintz::PredictorKind::Delta);
    run_benchmark<std::int32_t>("i32-sine-fire", 0, count, sprintz::PredictorKind::Fire);
    run_benchmark<std::int32_t>("i32-constant", 1, count, sprintz::PredictorKind::Fire);
    run_benchmark<std::int32_t>("i32-noise-fire", 2, count, sprintz::PredictorKind::Fire);
    sprintz::Options interleaved_options;
    interleaved_options.checkpoint_microblocks = 16;
    const std::size_t rows = 250'000;
    const std::size_t columns = 4;
    std::vector<std::int32_t> interleaved(rows * columns);
    const std::vector<std::int32_t> sine = make_benchmark_input<std::int32_t>(0, rows);
    const std::vector<std::int32_t> plateau = make_benchmark_input<std::int32_t>(1, rows);
    const std::vector<std::int32_t> noise = make_benchmark_input<std::int32_t>(2, rows);
    for (std::size_t row = 0; row < rows; ++row) {
        interleaved[row * columns + 0] = sine[row];
        interleaved[row * columns + 1] = plateau[row];
        interleaved[row * columns + 2] = noise[row];
        interleaved[row * columns + 3] = static_cast<std::int32_t>(row % 4096);
    }
    const auto begin = Clock::now();
    const std::vector<std::uint8_t> bundle =
        sprintz::encode_interleaved<std::int32_t>(interleaved.data(), rows, columns,
                                                    interleaved_options);
    const double encode_seconds = elapsed_seconds(begin, Clock::now());
    const auto decode_begin = Clock::now();
    const std::vector<std::int32_t> restored =
        sprintz::decode_interleaved<std::int32_t>(bundle);
    const double decode_seconds = elapsed_seconds(decode_begin, Clock::now());
    if (restored != interleaved) {
        std::printf("interleaved roundtrip verification failed\n");
        return 1;
    }
    const double raw_bytes = static_cast<double>(interleaved.size()) * sizeof(std::int32_t);
    std::printf("%-18s rows=%8zu cols=%zu packet=%10zu ratio=%6.2fx enc=%8.1f MB/s "
                "dec=%8.1f MB/s\n",
                "i32-interleaved", rows, columns, bundle.size(),
                raw_bytes / static_cast<double>(bundle.size()),
                raw_bytes / encode_seconds / 1.0e6,
                raw_bytes / decode_seconds / 1.0e6);
    return 0;
}
