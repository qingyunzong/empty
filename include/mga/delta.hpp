#ifndef MGA_DELTA_HPP
#define MGA_DELTA_HPP

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mga {

struct DeltaInfo {
    std::size_t oldSize = 0;
    std::size_t tokenCount = 0;
    std::size_t literalBytes = 0;
    std::size_t copiedBytes = 0;
    std::size_t encodedSize = 0;
};

class DeltaCodec {
public:
    [[nodiscard]] static std::vector<std::uint8_t>
    create(const std::vector<std::uint8_t>& older,
           const std::vector<std::uint8_t>& newer);

    [[nodiscard]] static std::vector<std::uint8_t>
    apply(const std::vector<std::uint8_t>& encoded,
          const std::vector<std::uint8_t>& newer);

    [[nodiscard]] static DeltaInfo inspect(const std::vector<std::uint8_t>& encoded);
};

class DeltaPatch {
public:
    DeltaPatch() = default;
    explicit DeltaPatch(std::vector<std::uint8_t> encoded);

    [[nodiscard]] static DeltaPatch create(const std::vector<std::uint8_t>& older,
                                           const std::vector<std::uint8_t>& newer);

    [[nodiscard]] std::vector<std::uint8_t> apply(
        const std::vector<std::uint8_t>& newer) const;
    [[nodiscard]] DeltaInfo info() const;
    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] const std::vector<std::uint8_t>& encoded() const noexcept;

private:
    std::vector<std::uint8_t> encoded_;
};

}

#endif
