# chunkio — 严格偶数对齐的只进流式分块解码库

面向 RIFF/IFF 一类“四字符码 + 32 位长度 + 偶对齐填充”的分块容器，
提供可直接嵌入工程的 header-only C++20 解码器。针对三类高危审计缺陷：

- 奇数载荷后忘记跳过隐式的 1 字节偶对齐填充，导致后续块头整体读偏；
- 内层子块声明的物理尺寸跨过外层列表剩余空间，引发越界读取；
- 长度求和发生无符号回绕，绕过边界检查。

## 目录结构

- `include/chunkio/stream_reader.hpp`：全部实现，无第三方依赖，可直接拷贝。
- `tests/stream_reader_test.cpp`：功能、边界、跨缓冲喂入与模糊测试。
- `tests/CMakeLists.txt`：默认开启 ASan + UBSan 的测试目标。

## 核心设计

### 1. 严格偶数对齐游标

- `alignEven()` 仅在全局流位置为奇数时消费 1 个填充字节，位置为偶数时空操作。
- 默认校验填充字节必须为 `0x00`，违反时返回 `Error::InvalidPadding`；
  传 `false` 可只跳过不校验。
- `endContainerAligned()` 在容器仍有剩余时先对齐再闭合，已耗尽则直接闭合，
  避免对零剩余帧重复读取。

### 2. 栈式父容器剩余空间裁剪

- `beginContainer(payload_size, expect_trailing_pad)` 用带溢出检查的加法
  计算物理尺寸（载荷 + 可选奇填充），一旦回绕或超出父容器剩余空间立即返回
  `Error::OutOfContainer`，且不压栈。
- 容器帧存于有界栈（默认深度 64，构造时可配），超出返回 `Error::TooDeep`。
- 每消费一个字节，栈上**所有**帧的剩余空间同步递减，因此任何读取都无法
  跨过最近的未闭合容器边界。
- `endContainer()` 仅当最内层帧剩余为 0 时弹栈；未耗尽时返回
  `Error::UnclosedContainer` 且保留帧状态，调用方可补齐后重试。

### 3. 只进、跨缓冲、原子化流式解码

- `feedZeroCopy()` 追加外部缓冲（调用方负责保活），`feedCopy()` 内部拷贝。
  喂入可按任意大小、在任意字节边界切分，读取自动跨越多个段。
- 所有读取在入口先做“容器剩余 / 64 位位置回绕 / 已缓冲字节数”三项检查，
  数据不足返回 `Error::NeedData` 且**不消费任何字节**，可在补数据后原样重试。
- 多字节整数与块头读取是原子的：缓冲不足时绝不部分消费，杜绝重试错位。
- 不做对齐指针转型或别名访问，字节拼装全部走移位，整数解码无 UB；
  拷贝使用 `std::memcpy`。

## 最小用法

```cpp
#include "chunkio/stream_reader.hpp"

chunkio::StreamReader reader;
reader.feedZeroCopy(std::span<const std::byte>(network_buffer));

while (reader.containerRemaining() > 0) {
    auto header = reader.readChunkHeader();
    if (header.status.error == chunkio::Error::NeedData) {
        // 继续 feed 后重试，读取状态未改变
        break;
    }
    const bool odd = (header.value.payload_size & 1U) == 1U;
    auto payload = reader.readBytes(
        static_cast<std::size_t>(header.value.payload_size));
    if (odd) {
        reader.alignEven();  // 跳过并校验隐式偶对齐填充
    }
}
```

容器（LIST）用 `beginContainer` / `endContainer` 包裹，子块尺寸自动受
父帧剩余空间裁剪，无法越界。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

测试目标默认带 `-fsanitize=address,undefined -fno-sanitize-recover=all`，
并以 `-fno-exceptions -fno-rtti` 编译，适合嵌入式约束。
若运行环境的 LSan 受限（如 ptrace 沙箱），用
`ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build` 运行，ASan/UBSan 的
越界与 UB 检测不受影响。

可用 `-DCHUNKIO_ENABLE_SANITIZERS=OFF` 关闭消毒选项。

## 错误码

| 错误 | 含义 |
| --- | --- |
| `NeedData` | 已缓冲数据不足，状态未变，补数据后重试 |
| `OutOfContainer` | 读取/开容器超出最近容器剩余空间，或尺寸回绕 |
| `InvalidPadding` | 偶对齐填充字节非零 |
| `TooDeep` | 容器嵌套深度超过构造上限 |
| `UnclosedContainer` | 容器未耗尽即闭合，或无容器可闭合 |
| `PositionOverflow` | 64 位流位置加法回绕 |
