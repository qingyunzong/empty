#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace webpguard::test {

inline void put_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
}

inline void put_u24(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xffu));
}

inline void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xffu));
    out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xffu));
}

inline void put_fourcc(std::vector<std::uint8_t>& out, const char tag[4]) {
    out.insert(out.end(), tag, tag + 4);
}

inline std::vector<std::uint8_t> chunk(const char tag[4],
                                       const std::vector<std::uint8_t>& body,
                                       bool omit_padding = false) {
    std::vector<std::uint8_t> out;
    put_fourcc(out, tag);
    put_u32(out, static_cast<std::uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    if (!omit_padding && (body.size() & 1u) != 0) {
        out.push_back(0);
    }
    return out;
}

inline std::vector<std::uint8_t> riff_wrap(const std::vector<std::uint8_t>& chunks,
                                           std::uint32_t declared_size_override = 0,
                                           bool truncate_declared = false) {
    std::vector<std::uint8_t> out;
    put_fourcc(out, "RIFF");
    std::uint32_t declared = static_cast<std::uint32_t>(chunks.size()) + 4u;
    if (truncate_declared) declared = declared_size_override;
    put_u32(out, declared);
    put_fourcc(out, "WEBP");
    out.insert(out.end(), chunks.begin(), chunks.end());
    return out;
}

inline std::vector<std::uint8_t> vp8_body(std::uint16_t width, std::uint16_t height) {
    std::vector<std::uint8_t> body;
    put_u16(body, 0x9d01u);
    put_u16(body, 0x2au);
    put_u16(body, 0x01u);
    body.push_back(0);
    body.push_back(static_cast<std::uint8_t>(width & 0xffu));
    body.push_back(static_cast<std::uint8_t>((width >> 8) & 0x3fu));
    body.push_back(static_cast<std::uint8_t>(height & 0xffu));
    body.push_back(static_cast<std::uint8_t>((height >> 8) & 0x3fu));
    put_u16(body, 0);
    body.resize(32, 0);
    return body;
}

inline std::vector<std::uint8_t> vp8l_body(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> body;
    body.push_back(0x2fu);
    put_u24(body, 0x4c5056u);
    std::uint32_t width_bits = (width - 1u) & 0x3fffu;
    std::uint32_t height_bits = (height - 1u) & 0x3fffu;
    std::uint32_t dimension_bits = width_bits | (height_bits << 14);
    put_u32(body, dimension_bits);
    body.resize(16, 0);
    return body;
}

inline std::vector<std::uint8_t> vp8x_body(std::uint8_t flags, std::uint32_t width,
                                           std::uint32_t height,
                                           std::uint32_t reserved = 0) {
    std::vector<std::uint8_t> body;
    body.push_back(flags);
    put_u24(body, reserved);
    put_u24(body, width - 1u);
    put_u24(body, height - 1u);
    return body;
}

inline std::vector<std::uint8_t> anim_body(std::uint32_t background,
                                           std::uint16_t loop_count) {
    std::vector<std::uint8_t> body;
    put_u32(body, background);
    put_u16(body, loop_count);
    return body;
}

inline std::vector<std::uint8_t> anmf_body(std::uint32_t x, std::uint32_t y,
                                           std::uint32_t width, std::uint32_t height,
                                           std::uint32_t duration, std::uint8_t flags,
                                           const std::vector<std::uint8_t>& payload,
                                           const char* payload_tag = "VP8 ") {
    std::vector<std::uint8_t> body;
    put_u24(body, x);
    put_u24(body, y);
    put_u24(body, width - 1u);
    put_u24(body, height - 1u);
    put_u32(body, duration);
    body.push_back(flags);
    auto encoded = chunk(payload_tag, payload);
    body.insert(body.end(), encoded.begin(), encoded.end());
    return body;
}

}  // namespace webpguard::test
