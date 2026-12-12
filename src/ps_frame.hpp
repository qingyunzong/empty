#pragma once

#include "ps_internal.hpp"

namespace ps_column_store::internal {

constexpr char kFrameMagic[4] = {'P', 'S', 'F', 'R'};
constexpr uint16_t kFrameVersion = 1;

enum FrameKind : uint32_t {
  kFrameBatch = 1,
  kFrameCheckpoint = 2,
  kFrameArchive = 3,
};

#pragma pack(push, 1)
struct FrameHeader {
  char magic[4];
  uint16_t version;
  uint16_t header_size;
  uint32_t kind;
  uint32_t flags;
  uint64_t sequence;
  uint64_t row_offset;
  uint64_t row_count;
  uint32_t column_count;
  uint32_t reserved0;
  uint64_t payload_len;
  uint32_t header_crc;
  uint32_t reserved1;
};
#pragma pack(pop)

static_assert(sizeof(FrameHeader) == 64);
static_assert(offsetof(FrameHeader, header_crc) == 56);

struct FrameRecord {
  uint64_t offset = 0;
  uint64_t end = 0;
  uint32_t kind = 0;
  uint64_t sequence = 0;
  uint64_t row_offset = 0;
  uint64_t row_count = 0;
  uint32_t column_count = 0;
  std::vector<uint8_t> payload;
};

int open_append_log(const fs::path& path);
void append_frame(int fd, uint32_t kind, uint64_t sequence,
                  uint64_t row_offset, uint64_t row_count,
                  uint32_t column_count, const std::vector<uint8_t>& payload);
std::vector<FrameRecord> recover_frames(const fs::path& path,
                                        bool truncate_tail);

}  // namespace ps_column_store::internal
