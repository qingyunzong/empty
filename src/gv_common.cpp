#include "gv/common.hpp"

#include <cstdio>

namespace gv {

bool is_valid_utf8(const std::uint8_t* data, std::size_t size) noexcept {
  std::size_t i = 0;
  while (i < size) {
    const std::uint8_t b = data[i];
    if (b < 0x80) {
      ++i;
      continue;
    }
    std::size_t extra = 0;
    std::uint32_t codepoint = 0;
    if ((b & 0xE0) == 0xC0) {
      extra = 1;
      codepoint = b & 0x1F;
      if (b < 0xC2) return false;  // overlong (includes C0/C1)
    } else if ((b & 0xF0) == 0xE0) {
      extra = 2;
      codepoint = b & 0x0F;
    } else if ((b & 0xF8) == 0xF0) {
      extra = 3;
      codepoint = b & 0x07;
    } else {
      return false;  // lone continuation / invalid lead
    }
    if (i + extra >= size) return false;  // truncated (need extra+1 bytes)
    for (std::size_t k = 1; k <= extra; ++k) {
      const std::uint8_t c = data[i + k];
      if ((c & 0xC0) != 0x80) return false;
      codepoint = (codepoint << 6) | (c & 0x3F);
    }
    if (extra == 2 && codepoint < 0x800) return false;       // overlong
    if (extra == 3 && codepoint < 0x10000) return false;      // overlong
    if (codepoint >= 0xD800 && codepoint <= 0xDFFF) return false;  // surrogates
    if (codepoint > 0x10FFFF) return false;
    i += extra + 1;
  }
  return true;
}

bool is_valid_object_path(std::string_view path) noexcept {
  if (path.empty() || path[0] != '/') return false;
  // Root path "/" is allowed.
  if (path.size() == 1) return true;
  std::size_t segment_start = 1;
  for (std::size_t i = 1; i <= path.size(); ++i) {
    const bool at_end = i == path.size();
    if (at_end || path[i] == '/') {
      if (i == segment_start) return false;  // empty segment (e.g. // or trailing /)
      for (std::size_t j = segment_start; j < i; ++j) {
        const char c = path[j];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
      }
      segment_start = i + 1;
    }
  }
  return true;
}

std::string to_hex(ByteSpan span) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  out.reserve(span.size() * 3);
  for (std::size_t i = 0; i < span.size(); ++i) {
    if (i) out.push_back(' ');
    out.push_back(digits[span[i] >> 4]);
    out.push_back(digits[span[i] & 0x0F]);
  }
  return out;
}

std::string to_hex(const std::vector<std::uint8_t>& bytes) {
  return to_hex(ByteSpan(bytes));
}

}  // namespace gv
