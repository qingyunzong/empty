#include "bsi/bit_sliced_index.hpp"

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <vector>

using namespace bsi;

int main() {
    constexpr std::size_t row_count = 10000;
    BitSlicedIndex index(row_count, Encoding::SignedOffset);

    for (std::size_t row = 0; row < row_count; ++row) {
        if (row % 37U == 0) {
            index.setNull(row);
        } else {
            const std::int64_t value =
                static_cast<std::int64_t>(row * 1000U) -
                static_cast<std::int64_t>(5'000'000);
            index.setSigned(row, value);
        }
    }
    index.compact();

    Bitmap all_rows(row_count, true);
    const Bitmap range_result =
        index.betweenSigned(all_rows, static_cast<std::int64_t>(-100000),
                            static_cast<std::int64_t>(100000));
    const AggregateResult aggregate = index.aggregate(all_rows);
    const std::vector<std::size_t> top_rows = index.topKRows(all_rows, 10);

    std::cout << index.stats() << '\n';
    std::cout << "between [-100000, 100000]: " << range_result.cardinality()
              << " rows\n";
    std::cout << "sum count: " << aggregate.count
              << ", average: " << aggregate.average << '\n';
    std::cout << "top 10 rows:";
    for (std::size_t row : top_rows) {
        std::cout << ' ' << row;
    }
    std::cout << '\n';
    return 0;
}
