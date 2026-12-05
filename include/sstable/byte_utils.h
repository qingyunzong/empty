#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace sstable {

using ByteSlice = std::string_view;

int CompareBytes(ByteSlice left, ByteSlice right);

uint16_t DecodeFixed16LE(const uint8_t* data);
uint32_t DecodeFixed32LE(const uint8_t* data);
uint64_t DecodeFixed64LE(const uint8_t* data);

void EncodeFixed16LE(uint8_t* data, uint16_t value);
void EncodeFixed32LE(uint8_t* data, uint32_t value);
void EncodeFixed64LE(uint8_t* data, uint64_t value);

void AppendFixed16LE(std::string* output, uint16_t value);
void AppendFixed32LE(std::string* output, uint32_t value);
void AppendFixed64LE(std::string* output, uint64_t value);

size_t Varint32Size(uint32_t value);
void AppendVarint32(std::string* output, uint32_t value);
bool ReadVarint32(const uint8_t* data, size_t remaining, uint32_t* value,
                  size_t* bytes_read);
bool ReadVarint32(ByteSlice input, size_t* position, uint32_t* value);

uint32_t Crc32c(ByteSlice data);

}  // namespace sstable
