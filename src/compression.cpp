#include "compression.hpp"

#include <array>
#include <limits>

#include "coding.hpp"

namespace mini_blobdb {

namespace {

constexpr std::size_t kWindowSize = 4096;
constexpr std::size_t kMaxMatch = 65535;
constexpr std::size_t kMinMatch = 3;
constexpr std::uint8_t kLiteralToken = 0;
constexpr std::uint8_t kMatchToken = 1;

std::size_t Hash3(const std::string& data, std::size_t pos) {
  const auto a = static_cast<std::size_t>(
      static_cast<unsigned char>(data[pos]));
  const auto b = static_cast<std::size_t>(
      static_cast<unsigned char>(data[pos + 1]));
  const auto c = static_cast<std::size_t>(
      static_cast<unsigned char>(data[pos + 2]));
  return (a * 65599U + b * 257U + c) % kWindowSize;
}

}  // namespace

std::string Lz77Compress(const std::string& input) {
  std::string output;
  if (input.size() < kMinMatch) {
    for (char byte : input) {
      AppendFixed8(&output, kLiteralToken);
      output.push_back(byte);
    }
    return output;
  }

  std::array<std::size_t, kWindowSize> head{};
  for (std::size_t& slot : head) {
    slot = std::numeric_limits<std::size_t>::max();
  }
  // Collision chain within the sliding window.
  std::vector<std::size_t> previous(input.size(),
                                    std::numeric_limits<std::size_t>::max());

  std::size_t pos = 0;
  while (pos < input.size()) {
    std::size_t best_distance = 0;
    std::size_t best_length = 0;

    if (pos + kMinMatch <= input.size()) {
      const std::size_t bucket = Hash3(input, pos);
      const std::size_t window_start =
          pos >= kWindowSize ? pos - kWindowSize : 0;
      std::size_t candidate = head[bucket];
      int chain_steps = 32;
      while (candidate != std::numeric_limits<std::size_t>::max() &&
             candidate >= window_start && chain_steps-- > 0) {
        std::size_t match_length = 0;
        const std::size_t max_length =
            std::min(kMaxMatch, input.size() - pos);
        while (match_length < max_length &&
               input[candidate + match_length] == input[pos + match_length]) {
          ++match_length;
        }
        if (match_length > best_length) {
          best_length = match_length;
          best_distance = pos - candidate;
        }
        candidate = previous[candidate];
      }
    }

    if (best_length >= kMinMatch) {
      AppendFixed8(&output, kMatchToken);
      AppendFixed16(&output, static_cast<std::uint16_t>(best_distance));
      AppendFixed16(&output, static_cast<std::uint16_t>(best_length));

      // Insert every covered position into the hash chains so subsequent
      // matches can reference content emitted as part of this match.
      const std::size_t end = pos + best_length;
      for (std::size_t inserted = pos; inserted < end; ++inserted) {
        if (inserted + kMinMatch <= input.size()) {
          const std::size_t bucket = Hash3(input, inserted);
          previous[inserted] = head[bucket];
          head[bucket] = inserted;
        }
      }
      pos = end;
    } else {
      AppendFixed8(&output, kLiteralToken);
      output.push_back(input[pos]);
      if (pos + kMinMatch <= input.size()) {
        const std::size_t bucket = Hash3(input, pos);
        previous[pos] = head[bucket];
        head[bucket] = pos;
      }
      ++pos;
    }
  }
  return output;
}

Status Lz77Decompress(const std::string& compressed, std::string* output) {
  output->clear();
  SliceReader reader(compressed);
  while (reader.remaining() > 0) {
    std::uint8_t token = 0;
    if (!reader.ReadFixed8(&token)) {
      return Status::Corruption("truncated compressed stream");
    }
    if (token == kLiteralToken) {
      std::uint8_t byte = 0;
      if (!reader.ReadFixed8(&byte)) {
        return Status::Corruption("truncated literal token");
      }
      output->push_back(static_cast<char>(byte));
    } else if (token == kMatchToken) {
      std::uint16_t distance = 0;
      std::uint16_t length = 0;
      if (!reader.ReadFixed16(&distance) ||
          !reader.ReadFixed16(&length)) {
        return Status::Corruption("truncated match token");
      }
      if (distance == 0 || length < kMinMatch ||
          distance > output->size()) {
        return Status::Corruption("invalid LZ77 back reference");
      }
      const std::size_t start = output->size() - distance;
      for (std::uint16_t i = 0; i < length; ++i) {
        output->push_back((*output)[start + i]);
      }
    } else {
      return Status::Corruption("unknown LZ77 token tag");
    }
  }
  return Status::Ok();
}

Status EncodePayload(CompressionType type, const std::string& input,
                     CompressionType* stored_type, std::string* output) {
  if (type == CompressionType::kNone) {
    *stored_type = CompressionType::kNone;
    *output = input;
    return Status::Ok();
  }
  if (type != CompressionType::kLz77) {
    return Status::InvalidArgument("unsupported compression type");
  }
  *stored_type = CompressionType::kLz77;
  *output = Lz77Compress(input);
  return Status::Ok();
}

Status DecodePayload(CompressionType stored_type,
                     const std::string& stored, std::string* output) {
  if (stored_type == CompressionType::kNone) {
    *output = stored;
    return Status::Ok();
  }
  if (stored_type != CompressionType::kLz77) {
    return Status::Corruption("unknown stored compression type");
  }
  return Lz77Decompress(stored, output);
}

}  // namespace mini_blobdb
