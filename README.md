# lz4frame_core

可嵌入的 C++17 LZ4 Frame（规范 v1.6.1）流式编解码核心库，零外部依赖，内置标准
xxHash32 实现，使用 `-Wall -Wextra -Wconversion -Werror` 严格编译。

## 目录结构

- `include/lz4frame/lz4frame.hpp`：公共 API（流式压缩器/解压器、一次性接口、错误码）。
- `include/lz4frame/xxhash32.hpp`：标准 xxHash32（流式与一次性，seed 可配）。
- `src/lz4_block.hpp` / `src/lz4_block.cpp`：LZ4 Block 编解码与 64 KiB 匹配窗口。
- `src/lz4frame.cpp`：Frame 层状态机（Header、Data Block、EndMark、校验、Skippable）。
- `tests/test_main.cpp`：覆盖全部需求点的自包含测试（约 32 万条断言）。

## 实现的规范要点

- 魔数 `0x184D2204`、FLG/BD、可选 8 字节 Content Size、可选 4 字节 DictID、
  Header Checksum `(xxHash32 >> 8) & 0xFF`、带最高位未压缩标志的 Data Block、
  EndMark `0x00000000`、可选 Content Checksum，以及 `0x184D2A50..0x184D2A5F`
  Skippable Frames（帧间出现，自动跳过并可回调）。
- Block 解码精确处理重叠拷贝：`matchLength < offset` 走单次 `memcpy`，
  `offset <= matchLength`（含 `offset=1` RLE）按字节展开，越界 `offset` 立即报
  `BlockOutOfRange`。压缩器保证末 5 字节为纯字面量、匹配只在剩余 >= 12 字节时启动。
- Dependent 模式维护跨块 64 KiB 滑动历史与持久哈希表；外部字典在帧首预热，
  仅保留字典尾部 64 KiB，并通过帧头 DictID 校验。
- 压缩/解压均为真正的增量状态机，输入可按任意分片（逐字节或随机 17 字节）喂入；
  Header/Block/Content Checksum、Content Size 不匹配均立即报错并锁存错误码。

## 快速使用

```cpp
#include "lz4frame/lz4frame.hpp"

lz4f::CompressOptions opts;
opts.blockMode = lz4f::BlockMode::Dependent;
std::vector<std::uint8_t> packed;
lz4f::compressFrame(data, size, opts, packed);

std::vector<std::uint8_t> plain;
lz4f::decompressFrame(packed.data(), packed.size(), plain);
```

流式接口使用 `FrameCompressor::write/drain/finish` 与
`FrameDecompressor::feed/drain`，任意分片大小均可；错误通过 `error()` 取
`ErrorCode`，`errorString()` 提供可读描述。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```
