#include <sprintz/sprintz.hpp>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_check_count = 0;
int g_failure_count = 0;

void report_failure(const char* file, int line, const std::string& message) {
    ++g_failure_count;
    std::printf("FAIL %s:%d: %s\n", file, line, message.c_str());
}

#define SPRINTZ_EXPECT_TRUE(condition)                                                     \
    do {                                                                                   \
        ++g_check_count;                                                                   \
        if (!(condition)) {                                                                \
            report_failure(__FILE__, __LINE__, "expected true: " #condition);              \
        }                                                                                  \
    } while (0)

#define SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(expression)                                     \
    do {                                                                                   \
        ++g_check_count;                                                                   \
        bool sprintz_test_caught = false;                                                  \
        try {                                                                              \
            static_cast<void>(expression);                                                 \
        } catch (const sprintz::SprintzError&) {                                           \
            sprintz_test_caught = true;                                                    \
        } catch (const std::exception& exception) {                                         \
            report_failure(__FILE__, __LINE__,                                             \
                           std::string("wrong exception type: ") + exception.what());     \
        }                                                                                  \
        if (!sprintz_test_caught) {                                                        \
            report_failure(__FILE__, __LINE__, "expected sprintz::SprintzError");          \
        }                                                                                  \
    } while (0)

template <class T>
T cast_sample(std::int64_t value) {
    return static_cast<T>(value);
}

template <class T>
std::vector<T> make_step_sequence(std::size_t size) {
    std::vector<T> values(size);
    const std::int64_t minimum = std::numeric_limits<T>::min();
    const std::int64_t maximum = std::numeric_limits<T>::max();
    for (std::size_t i = 0; i < size; ++i) {
        std::int64_t value = 0;
        if (i < size / 8) {
            value = 0;
        } else if (i < size / 4) {
            value = 1000;
        } else if (i < size / 2) {
            value = -1000;
        } else if (i < size * 3 / 4) {
            value = maximum;
        } else if (i < size * 7 / 8) {
            value = minimum;
        } else {
            value = 0;
        }
        values[i] = cast_sample<T>(value);
    }
    return values;
}

template <class T>
std::vector<T> make_sine_sequence(std::size_t size) {
    const double amplitude = sizeof(T) == 2 ? 28000.0 : 1000000000.0;
    const double period = sizeof(T) == 2 ? 64.0 : 256.0;
    std::vector<T> values(size);
    for (std::size_t i = 0; i < size; ++i) {
        const double angle = 2.0 * std::acos(-1.0) * static_cast<double>(i) / period;
        values[i] = cast_sample<T>(std::llround(amplitude * std::sin(angle)));
    }
    return values;
}

template <class T>
std::vector<T> make_plateau_sequence(std::size_t size) {
    const std::int64_t plateau_values[] = {
        sizeof(T) == 2 ? 12345 : -123456789,
        sizeof(T) == 2 ? -23456 : 765432101,
        static_cast<std::int64_t>(std::numeric_limits<T>::max() / 2),
        static_cast<std::int64_t>(std::numeric_limits<T>::min() / 2),
    };
    std::vector<T> values(size);
    const std::size_t segment = std::max<std::size_t>(1, size / 4);
    for (std::size_t i = 0; i < size; ++i) {
        values[i] = cast_sample<T>(plateau_values[i / segment % 4]);
    }
    return values;
}

template <class T>
std::vector<T> make_noise_sequence(std::size_t size, std::uint64_t seed) {
    std::mt19937_64 random(seed);
    std::uniform_int_distribution<std::int64_t> distribution(
        std::numeric_limits<T>::min(), std::numeric_limits<T>::max());
    std::vector<T> values(size);
    for (T& value : values) {
        value = static_cast<T>(distribution(random));
    }
    return values;
}

std::vector<std::pair<std::size_t, std::size_t>> deterministic_ranges(
    std::size_t size, std::uint16_t checkpoint_microblocks) {
    std::vector<std::pair<std::size_t, std::size_t>> ranges;
    ranges.emplace_back(0, size);
    ranges.emplace_back(0, 0);
    if (size >= 1) {
        ranges.emplace_back(0, 1);
        ranges.emplace_back(size - 1, size);
    }
    const std::size_t group_samples = static_cast<std::size_t>(checkpoint_microblocks) * 8U;
    for (std::size_t boundary = 0; boundary <= size; boundary += group_samples) {
        ranges.emplace_back(boundary, std::min(size, boundary + 1));
        ranges.emplace_back(boundary, std::min(size, boundary + group_samples));
        if (boundary > 0) {
            ranges.emplace_back(boundary - 1, std::min(size, boundary + 1));
            ranges.emplace_back(boundary - 1, std::min(size, boundary + group_samples));
        }
    }
    return ranges;
}

template <class T>
void check_roundtrip_and_slices(const std::vector<T>& input,
                                sprintz::PredictorKind predictor,
                                std::uint16_t checkpoint_microblocks) {
    sprintz::Options options;
    options.predictor = predictor;
    options.checkpoint_microblocks = checkpoint_microblocks;

    const std::vector<std::uint8_t> packet = sprintz::encode<T>(input, options);
    const std::vector<T> decoded_pointer = sprintz::decode<T>(packet.data(), packet.size());
    SPRINTZ_EXPECT_TRUE(decoded_pointer == input);

    const std::vector<T> decoded_vector = sprintz::decode<T>(packet);
    SPRINTZ_EXPECT_TRUE(decoded_vector == input);

    const sprintz::FrameInfo info = sprintz::inspect_frame(packet.data(), packet.size());
    SPRINTZ_EXPECT_TRUE(info.sample_count == input.size());
    const std::uint64_t microblocks = (static_cast<std::uint64_t>(input.size()) + 7ULL) / 8ULL;
    const std::uint32_t expected_groups = static_cast<std::uint32_t>(
        (microblocks + checkpoint_microblocks - 1ULL) / checkpoint_microblocks);
    SPRINTZ_EXPECT_TRUE(info.checkpoint_count == expected_groups);
    SPRINTZ_EXPECT_TRUE(packet.size() >= sprintz::kHeaderSize);

    for (const auto& range : deterministic_ranges(input.size(), checkpoint_microblocks)) {
        const std::size_t begin = range.first;
        const std::size_t end = range.second;
        const std::vector<T> slice =
            sprintz::decode_range<T>(packet.data(), packet.size(), begin, end);
        const std::vector<T> expected(input.begin() + static_cast<std::ptrdiff_t>(begin),
                                      input.begin() + static_cast<std::ptrdiff_t>(end));
        SPRINTZ_EXPECT_TRUE(slice == expected);
    }

    std::mt19937_64 random(0x5151A7EULL + input.size() + checkpoint_microblocks +
                           static_cast<std::uint64_t>(predictor));
    std::uniform_int_distribution<std::size_t> offset_distribution(0, input.size());
    for (int iteration = 0; iteration < 80; ++iteration) {
        std::size_t begin = offset_distribution(random);
        std::size_t end = offset_distribution(random);
        if (begin > end) {
            std::swap(begin, end);
        }
        const std::vector<T> slice = sprintz::decode_range<T>(packet, begin, end);
        const std::vector<T> expected(input.begin() + static_cast<std::ptrdiff_t>(begin),
                                      input.begin() + static_cast<std::ptrdiff_t>(end));
        SPRINTZ_EXPECT_TRUE(slice == expected);
    }
}

template <class T>
void check_core_patterns() {
    const std::vector<T> step = make_step_sequence<T>(4096);
    const std::vector<T> sine = make_sine_sequence<T>(4096);
    const std::vector<T> plateau = make_plateau_sequence<T>(4096);
    const std::vector<T> noise = make_noise_sequence<T>(4096, sizeof(T) * 991 + 17);

    const std::vector<const std::vector<T>*> patterns = {&step, &sine, &plateau, &noise};
    for (const std::vector<T>* pattern : patterns) {
        for (sprintz::PredictorKind predictor :
             {sprintz::PredictorKind::Fire, sprintz::PredictorKind::Delta}) {
            for (std::uint16_t checkpoint : {1U, 2U, 16U}) {
                check_roundtrip_and_slices(*pattern, predictor, checkpoint);
            }
        }
    }

    const std::vector<std::size_t> sizes = {
        0, 1, 2, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65,
        127, 128, 129, 255, 256, 257, 1023, 1024, 1025};
    for (std::size_t size : sizes) {
        std::vector<T> edge = make_noise_sequence<T>(size, static_cast<std::uint64_t>(size) * 31 + 5);
        if (size >= 4) {
            edge[0] = std::numeric_limits<T>::min();
            edge[1] = std::numeric_limits<T>::max();
            edge[2] = 0;
            edge[3] = static_cast<T>(-1);
        }
        check_roundtrip_and_slices(edge, sprintz::PredictorKind::Fire, 1);
        check_roundtrip_and_slices(edge, sprintz::PredictorKind::Delta, 16);
    }
}

template <class T>
void check_interleaved_layout() {
    constexpr std::size_t rows = 1024;
    constexpr std::size_t columns = 3;
    const std::vector<T> column_zero = make_step_sequence<T>(rows);
    const std::vector<T> column_one = make_sine_sequence<T>(rows);
    const std::vector<T> column_two = make_plateau_sequence<T>(rows);

    std::vector<T> interleaved(rows * columns);
    for (std::size_t row = 0; row < rows; ++row) {
        interleaved[row * columns + 0] = column_zero[row];
        interleaved[row * columns + 1] = column_one[row];
        interleaved[row * columns + 2] = column_two[row];
    }

    sprintz::Options options;
    options.predictor = sprintz::PredictorKind::Fire;
    options.checkpoint_microblocks = 8;
    const std::vector<std::uint8_t> bundle =
        sprintz::encode_interleaved<T>(interleaved.data(), rows, columns, options);
    const std::vector<T> restored = sprintz::decode_interleaved<T>(bundle.data(), bundle.size());
    SPRINTZ_EXPECT_TRUE(restored == interleaved);

    const std::vector<T> restored_vector = sprintz::decode_interleaved<T>(bundle);
    SPRINTZ_EXPECT_TRUE(restored_vector == interleaved);

    for (std::size_t column = 0; column < columns; ++column) {
        for (const auto& range : deterministic_ranges(rows, options.checkpoint_microblocks)) {
            const std::vector<T> slice = sprintz::decode_interleaved_column_range<T>(
                bundle.data(), bundle.size(), column, range.first, range.second);
            const std::vector<T> expected_column =
                column == 0 ? column_zero : column == 1 ? column_one : column_two;
            const std::vector<T> expected(
                expected_column.begin() + static_cast<std::ptrdiff_t>(range.first),
                expected_column.begin() + static_cast<std::ptrdiff_t>(range.second));
            SPRINTZ_EXPECT_TRUE(slice == expected);
        }
    }

    const std::vector<T> row_slice =
        sprintz::decode_interleaved_rows<T>(bundle.data(), bundle.size(), 123, 789);
    std::vector<T> expected_row_slice((789 - 123) * columns);
    for (std::size_t row = 123; row < 789; ++row) {
        for (std::size_t column = 0; column < columns; ++column) {
            expected_row_slice[(row - 123) * columns + column] = interleaved[row * columns + column];
        }
    }
    SPRINTZ_EXPECT_TRUE(row_slice == expected_row_slice);

    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
        sprintz::decode_interleaved_column_range<T>(bundle.data(), bundle.size(), 99, 0, 10));
}

template <class T>
std::vector<std::uint8_t> zero_packet(std::size_t sample_count) {
    const std::vector<T> zeros(sample_count, static_cast<T>(0));
    sprintz::Options options;
    options.checkpoint_microblocks = 16;
    return sprintz::encode<T>(zeros, options);
}

void check_malformed_packets() {
    const std::vector<std::int16_t> zeros_i16(256, 0);
    sprintz::Options checkpoint_options;
    checkpoint_options.checkpoint_microblocks = 16;
    const std::vector<std::uint8_t> zero_packet_i16 =
        sprintz::encode<std::int16_t>(zeros_i16, checkpoint_options);
    const sprintz::FrameInfo zero_info =
        sprintz::inspect_frame(zero_packet_i16.data(), zero_packet_i16.size());
    SPRINTZ_EXPECT_TRUE(zero_packet_i16[zero_info.body_offset] == sprintz::kRunMarker);

    std::vector<std::uint8_t> bad_magic = zero_packet_i16;
    bad_magic[0] = static_cast<std::uint8_t>('X');
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
        sprintz::decode<std::int16_t>(bad_magic.data(), bad_magic.size()));

    const std::size_t truncation_cuts[] = {
        0, 1, 3, 4, 23, 24, zero_info.body_offset,
        zero_info.body_offset + 1, zero_packet_i16.size() - 1};
    for (std::size_t cut : truncation_cuts) {
        SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
            sprintz::decode<std::int16_t>(zero_packet_i16.data(), cut));
    }

    std::mt19937_64 truncation_random(20261208);
    for (int i = 0; i < 120; ++i) {
        const std::size_t cut =
            static_cast<std::size_t>(truncation_random() % zero_packet_i16.size());
        SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
            sprintz::decode<std::int16_t>(zero_packet_i16.data(), cut));
    }

    std::vector<std::uint8_t> run_overflow = zero_packet_i16;
    const std::size_t run_count_offset = zero_info.body_offset + 1;
    run_overflow[run_count_offset] = 0xFF;
    run_overflow[run_count_offset + 1] = 0xFF;
    run_overflow[run_count_offset + 2] = 0xFF;
    run_overflow[run_count_offset + 3] = 0xFF;
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
        sprintz::decode<std::int16_t>(run_overflow.data(), run_overflow.size()));

    std::vector<std::uint8_t> run_zero = zero_packet_i16;
    run_zero[run_count_offset] = 0;
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
        sprintz::decode<std::int16_t>(run_zero.data(), run_zero.size()));

    const std::vector<std::int16_t> noise_i16 = make_noise_sequence<std::int16_t>(512, 42);
    const std::vector<std::uint8_t> noise_packet_i16 = sprintz::encode<std::int16_t>(noise_i16);
    const sprintz::FrameInfo noise_info_i16 =
        sprintz::inspect_frame(noise_packet_i16.data(), noise_packet_i16.size());
    const std::size_t width_position_i16 =
        static_cast<std::size_t>(noise_info_i16.checkpoints.front().record_offset);
    SPRINTZ_EXPECT_TRUE(noise_packet_i16[width_position_i16] >= 1);
    SPRINTZ_EXPECT_TRUE(noise_packet_i16[width_position_i16] <= 18);
    std::vector<std::uint8_t> bad_width_i16 = noise_packet_i16;
    bad_width_i16[width_position_i16] = 19;
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
        sprintz::decode<std::int16_t>(bad_width_i16.data(), bad_width_i16.size()));
    bad_width_i16[width_position_i16] = 0x80;
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
        sprintz::decode<std::int16_t>(bad_width_i16.data(), bad_width_i16.size()));

    const std::vector<std::int32_t> noise_i32 = make_noise_sequence<std::int32_t>(512, 43);
    const std::vector<std::uint8_t> noise_packet_i32 =
        sprintz::encode<std::int32_t>(noise_i32, sprintz::Options{sprintz::PredictorKind::Fire, 16});
    const sprintz::FrameInfo noise_info_i32 =
        sprintz::inspect_frame(noise_packet_i32.data(), noise_packet_i32.size());
    const std::size_t width_position_i32 =
        static_cast<std::size_t>(noise_info_i32.checkpoints.front().record_offset);
    SPRINTZ_EXPECT_TRUE(noise_packet_i32[width_position_i32] >= 1);
    SPRINTZ_EXPECT_TRUE(noise_packet_i32[width_position_i32] <= 34);
    std::vector<std::uint8_t> bad_width_i32 = noise_packet_i32;
    bad_width_i32[width_position_i32] = 35;
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
        sprintz::decode<std::int32_t>(bad_width_i32.data(), bad_width_i32.size()));

    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(sprintz::decode<std::int32_t>(
        noise_packet_i16.data(), noise_packet_i16.size()));
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(sprintz::decode<std::int16_t>(
        noise_packet_i32.data(), noise_packet_i32.size()));

    std::vector<std::uint8_t> bad_checkpoint_offset = zero_packet_i16;
    sprintz::ByteWriter offset_writer;
    offset_writer.put_u64(std::numeric_limits<std::uint64_t>::max());
    for (int i = 0; i < 8; ++i) {
        bad_checkpoint_offset[sprintz::kHeaderSize + static_cast<std::size_t>(i)] =
            offset_writer.data()[i];
    }
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(
        sprintz::decode<std::int16_t>(bad_checkpoint_offset.data(),
                                      bad_checkpoint_offset.size()));

    std::vector<std::uint8_t> truncated_payload = noise_packet_i32;
    truncated_payload.resize(width_position_i32 + 1);
    SPRINTZ_EXPECT_THROW_SPRINTZ_ERROR(sprintz::decode<std::int32_t>(
        truncated_payload.data(), truncated_payload.size()));
}

void check_compression_and_metadata() {
    const std::vector<std::int16_t> constant_i16 = make_plateau_sequence<std::int16_t>(8192);
    const std::vector<std::uint8_t> packet_i16 = sprintz::encode<std::int16_t>(constant_i16);
    SPRINTZ_EXPECT_TRUE(packet_i16.size() < constant_i16.size() * sizeof(std::int16_t) / 4);

    const std::vector<std::int32_t> constant_i32(8192, -123456789);
    const std::vector<std::uint8_t> packet_i32 = sprintz::encode<std::int32_t>(constant_i32);
    SPRINTZ_EXPECT_TRUE(packet_i32.size() < constant_i32.size() * sizeof(std::int32_t) / 8);

    {
        sprintz::ByteReader record_reader(packet_i32.data(), packet_i32.size());
        const sprintz::FrameInfo record_info = sprintz::read_frame_header(record_reader);
        std::size_t run_records = 0;
        std::size_t data_records = 0;
        std::uint32_t only_run_count = 0;
        std::uint64_t microblock = 0;
        const std::uint64_t total_microblocks = (constant_i32.size() + 7ULL) / 8ULL;
        while (microblock < total_microblocks) {
            const std::uint8_t marker = record_reader.read_u8();
            if (marker == sprintz::kRunMarker) {
                only_run_count = record_reader.read_u32();
                ++run_records;
                microblock += only_run_count;
            } else if (marker == sprintz::kTailMarker) {
                const std::uint8_t width = record_reader.read_u8();
                const std::uint8_t count = record_reader.read_u8();
                record_reader.read_bytes((static_cast<std::size_t>(count) * width + 7U) / 8U);
                ++data_records;
                ++microblock;
            } else {
                const std::uint8_t width = marker;
                record_reader.read_bytes(width);
                ++data_records;
                ++microblock;
            }
        }
        SPRINTZ_EXPECT_TRUE(run_records == 1);
        SPRINTZ_EXPECT_TRUE(data_records == 1);
        SPRINTZ_EXPECT_TRUE(only_run_count == total_microblocks - 1);
        SPRINTZ_EXPECT_TRUE(record_reader.remaining() == 0);
    }

    const std::vector<std::int16_t> sine = make_sine_sequence<std::int16_t>(8192);
    const std::vector<std::uint8_t> sine_packet = sprintz::encode<std::int16_t>(sine);
    SPRINTZ_EXPECT_TRUE(sine_packet.size() < sine.size() * sizeof(std::int16_t));

    SPRINTZ_EXPECT_TRUE(std::string(sprintz::version()) == "1.0.0");
}

}  // namespace

int main() {
    check_core_patterns<std::int16_t>();
    check_core_patterns<std::int32_t>();
    check_interleaved_layout<std::int16_t>();
    check_interleaved_layout<std::int32_t>();
    check_malformed_packets();
    check_compression_and_metadata();

    std::printf("Sprintz tests: %d checks, %d failures\n", g_check_count, g_failure_count);
    return g_failure_count == 0 ? 0 : 1;
}
