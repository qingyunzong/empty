#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

#include "config.hpp"
#include "detail/byte_order.hpp"
#include "error.hpp"

namespace scsiparse {

enum class SenseFormat : unsigned char {
    fixed,       // response code 0x70 / 0x71 (VALID bit may set bit 7)
    descriptor,  // response code 0x72 / 0x73
};

// A single (possibly nested) TLV sense descriptor. payload is a sub-span of
// the caller-owned frame; no bytes are copied or allocated.
struct DescriptorNode {
    std::uint8_t type = 0;
    std::size_t offset = 0;                 // absolute frame offset of type byte
    std::size_t length = 0;                 // descriptor additional length
    std::span<const std::byte> payload;     // length bytes following the header
    unsigned depth = 0;                     // 0 for top-level descriptors
};

// Policy hook for multi-level closure. Returning true marks a descriptor type
// as a container whose payload is itself a descriptor list and must close
// exactly. Returning nullptr (the default) enforces flat SPC-4 chains.
using ContainerPolicy = bool (*)(std::uint8_t descriptor_type) noexcept;

class SenseView {
public:
    // All fields are plain scalars with sentinel values, so a validated view
    // never requires zero-initialization or optional bookkeeping. This keeps
    // the hot parse path free of stack clears or block memory moves.
    static constexpr std::uint64_t kNoInformation = 0xFFFF'FFFF'FFFF'FFFFull;
    static constexpr std::uint16_t kNoByte = 0xFFFFu;

    constexpr SenseView() noexcept
        : information_(kNoInformation), asc_(kNoByte), ascq_(kNoByte) {}

    [[nodiscard]] constexpr std::span<const std::byte> bytes() const noexcept {
        return frame_;
    }
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return frame_.size();
    }
    [[nodiscard]] constexpr SenseFormat format() const noexcept {
        return format_;
    }
    [[nodiscard]] constexpr bool is_fixed() const noexcept {
        return format_ == SenseFormat::fixed;
    }
    [[nodiscard]] constexpr bool is_descriptor() const noexcept {
        return format_ == SenseFormat::descriptor;
    }
    [[nodiscard]] constexpr std::uint8_t response_code() const noexcept {
        return response_code_;
    }
    [[nodiscard]] constexpr bool valid_bit() const noexcept {
        return valid_;
    }
    [[nodiscard]] constexpr std::uint8_t sense_key() const noexcept {
        return sense_key_;
    }
    // False when the INFORMATION field is absent (fixed frame shorter than 12
    // bytes or a descriptor-format frame, which carries no INFORMATION field).
    [[nodiscard]] constexpr std::optional<std::uint64_t>
    information() const noexcept {
        return information_ == kNoInformation ? std::nullopt
                                              : std::optional{information_};
    }
    [[nodiscard]] constexpr std::optional<std::uint8_t>
    additional_sense_code() const noexcept {
        return asc_ == kNoByte ? std::nullopt : std::optional{asc_};
    }
    [[nodiscard]] constexpr std::optional<std::uint8_t>
    additional_sense_code_qualifier() const noexcept {
        return ascq_ == kNoByte ? std::nullopt : std::optional{ascq_};
    }
    // Raw declared additional length: one byte (fixed) or big-endian 16-bit
    // (descriptor) as carried on the wire.
    [[nodiscard]] constexpr std::uint16_t declared_additional_length() const
        noexcept {
        return additional_length_;
    }
    [[nodiscard]] constexpr std::size_t descriptor_count() const noexcept {
        return descriptor_count_;
    }

private:
    friend constexpr std::pair<SenseView, ParseResult>
    parse_sense(std::span<const std::byte>, SenseParseConfig) noexcept;

    std::span<const std::byte> frame_;
    SenseFormat format_ = SenseFormat::fixed;
    std::uint8_t response_code_ = 0;
    std::uint8_t sense_key_ = 0;
    std::uint16_t additional_length_ = 0;
    std::size_t descriptor_count_ = 0;
    bool valid_ = false;
    std::uint64_t information_ = kNoInformation;
    std::uint16_t asc_ = kNoByte;
    std::uint16_t ascq_ = kNoByte;
};

namespace detail {

// Fast closure/count path for the top-level descriptor chain. It avoids
// materializing a DescriptorNode (and its span) per element, which keeps the
// common validation-only hot path to a handful of integer instructions.
constexpr ParseResult count_region(std::span<const std::byte> region,
                                   std::size_t origin,
                                   std::size_t& count) noexcept {
    std::size_t pos = 0;
    while (pos < region.size()) {
        if (region.size() - pos < 2u) {
            return ParseResult{ParseError::descriptor_truncated, origin + pos};
        }
        const std::size_t length = load_u8(region.data() + pos + 1u);
        const std::size_t descriptor_size = length + 2u;
        if (descriptor_size > region.size() - pos) {
            return ParseResult{ParseError::descriptor_length_mismatch,
                               origin + pos};
        }
        pos += descriptor_size;
        ++count;
    }
    return ParseResult{};
}

template <class Visitor>
constexpr ParseResult walk_region(std::span<const std::byte> region,
                                  std::size_t origin,
                                  unsigned depth,
                                  const SenseParseConfig& config,
                                  ContainerPolicy is_container,
                                  Visitor& visitor,
                                  std::size_t* top_level_count)
    noexcept(noexcept(visitor(std::declval<DescriptorNode>()))) {
    std::size_t pos = 0;
    while (pos < region.size()) {
        // Every descriptor needs at least type + length.
        if (region.size() - pos < 2u) {
            return ParseResult{ParseError::descriptor_truncated, origin + pos};
        }
        const std::uint8_t type = load_u8(region.data() + pos);
        const std::size_t length = load_u8(region.data() + pos + 1);
        const std::size_t descriptor_size = length + 2u;
        // A descriptor that runs past its enclosing region means the
        // additional-length declaration does not match the descriptor list.
        if (descriptor_size > region.size() - pos) {
            return ParseResult{ParseError::descriptor_length_mismatch,
                               origin + pos};
        }

        DescriptorNode node;
        node.type = type;
        node.offset = origin + pos;
        node.length = length;
        node.payload = region.subspan(pos + 2u, length);
        node.depth = depth;
        visitor(node);
        if (top_level_count != nullptr) {
            ++*top_level_count;
        }

        if (is_container != nullptr && is_container(type)) {
            if (depth >= config.max_descriptor_depth) {
                return ParseResult{ParseError::recursion_exceeded,
                                   node.offset};
            }
            const ParseResult nested =
                walk_region(node.payload, node.offset + 2u, depth + 1u,
                            config, is_container, visitor, nullptr);
            if (!nested.ok()) {
                return nested;
            }
        }
        pos += descriptor_size;
    }
    return ParseResult{};
}

} // namespace detail

[[nodiscard]] constexpr std::pair<SenseView, ParseResult>
parse_sense(std::span<const std::byte> frame,
            SenseParseConfig config = {}) noexcept {
    if (frame.empty()) {
        return {SenseView{}, ParseResult{ParseError::empty_frame, 0}};
    }

    const std::uint8_t raw_code = detail::load_u8(frame.data());
    const std::uint8_t response_code = static_cast<std::uint8_t>(raw_code & 0x7Fu);
    const bool valid_bit = (raw_code & 0x80u) != 0u;

    SenseFormat format;
    if (response_code == 0x70u || response_code == 0x71u) {
        format = SenseFormat::fixed;
    } else if (response_code == 0x72u || response_code == 0x73u) {
        format = SenseFormat::descriptor;
    } else {
        return {SenseView{},
                ParseResult{ParseError::unsupported_response_code, 0}};
    }

    if (frame.size() < 8u) {
        return {SenseView{}, ParseResult{ParseError::truncated, frame.size()}};
    }

    SenseView view;
    view.format_ = format;
    view.response_code_ = raw_code;
    view.valid_ = valid_bit;

    if (format == SenseFormat::fixed) {
        const std::size_t additional = detail::load_u8(frame.data() + 7u);
        view.additional_length_ = static_cast<std::uint16_t>(additional);
        if (additional > config.max_fixed_additional_length) {
            return {SenseView{},
                    ParseResult{ParseError::additional_length_overflow, 7}};
        }
        const std::size_t declared_size = additional + 8u;
        std::size_t validated_size = declared_size;
        if (declared_size > frame.size()) {
            if (config.strict_truncation) {
                return {SenseView{},
                        ParseResult{ParseError::truncated, 8}};
            }
            validated_size = frame.size();
        }
        view.frame_ = frame.first(validated_size);
        view.sense_key_ =
            static_cast<std::uint8_t>(detail::load_u8(frame.data() + 2u) & 0x0Fu);
        view.information_ = detail::load_be32(frame.data() + 3u);
        if (view.frame_.size() >= 13u) {
            view.asc_ = detail::load_u8(frame.data() + 12u);
            view.ascq_ = detail::load_u8(frame.data() + 13u);
        }
        return {view, ParseResult{}};
    }

 // Descriptor format: ADDITIONAL SENSE LENGTH is big-endian 16-bit at 6..7.
    const std::uint16_t additional = detail::load_be16(frame.data() + 6u);
    view.additional_length_ = additional;
    view.sense_key_ =
        static_cast<std::uint8_t>(detail::load_u8(frame.data() + 1u) & 0x0Fu);

    const std::size_t declared_end =
        static_cast<std::size_t>(additional) + 8u;
    std::span<const std::byte> descriptor_region;
    if (declared_end > frame.size()) {
        if (config.strict_truncation) {
            return {SenseView{}, ParseResult{ParseError::truncated, 8}};
        }
        descriptor_region = frame.subspan(8u);
        view.frame_ = frame;
    } else {
        descriptor_region = frame.subspan(8u, additional);
        view.frame_ = frame.first(declared_end);
    }

    const ParseResult closure =
        detail::count_region(descriptor_region, 8u,
                             view.descriptor_count_);
    if (!closure.ok()) {
        return {SenseView{}, closure};
    }
    return {view, ParseResult{}};
}

// Visits every descriptor in a validated descriptor-format sense frame.
// When is_container is supplied, payloads of matching descriptor types are
// recursively walked as nested descriptor lists with exact closure.
template <class Visitor>
ParseResult walk_descriptors(const SenseView& view,
                             Visitor&& visitor,
                             ContainerPolicy is_container = nullptr,
                             SenseParseConfig config = {})
    noexcept(noexcept(visitor(std::declval<DescriptorNode>()))) {
    if (!view.is_descriptor()) {
        return ParseResult{ParseError::not_descriptor_format, 0};
    }
    const std::span<const std::byte> region = view.bytes().subspan(8u);
    Visitor& local_visitor = visitor;
    return detail::walk_region(region, 8u, 0u, config, is_container,
                               local_visitor, nullptr);
}

[[nodiscard]] inline std::pair<SenseView, ParseResult>
parse_sense(const void* data, std::size_t size,
            SenseParseConfig config = {}) noexcept {
    return parse_sense(detail::as_bytes(data, size), config);
}

[[nodiscard]] inline std::pair<SenseView, ParseResult>
parse_sense(std::span<const std::uint8_t> frame,
            SenseParseConfig config = {}) noexcept {
    return parse_sense(detail::as_bytes(frame), config);
}

} // namespace scsiparse
