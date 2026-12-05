# CBOR C++17 编解码与确定性校验库

面向 CoAP / FIDO2 / COSE、协议网关和内容寻址场景的嵌入式 CBOR（RFC 8949）库。仅依赖 C++17 标准库，提供静态库 `cbor`、公共头 `include/cbor/cbor.hpp` 和完整测试。

## 能力

- 完整支持 Major Type 0..7：
  - 无符号整数 `uint64_t`。
  - 负整数以 CBOR argument `N` 表示，逻辑值为 `-1 - N`；`N = UINT64_MAX` 精确表示 `-2^64`，不经过溢出的 `int64_t`。
  - 字节串、严格 UTF-8 文本串（拒绝过长编码、代理区和非法续字节）。
  - 数组、Map、Tag；内置 Tag 0/1 时间和 Tag 2/3 大整数的编解码支持。
  - `false/true/null/undefined` 与原始 Simple Value。
  - 手写 IEEE 754 binary16 比特转换，覆盖次正规数、正规数、无穷和 NaN；支持 binary32/binary64。
- RFC 8949 Preferred Serialization 与 Core Deterministic Encoding：
  - 整数和长度使用最短 Additional Information。
  - 浮点按无损原则从 `float64 -> float32 -> float16` 缩减。
  - Map 按确定性编码后的原始字节字典序升序输出，拒绝重复键。
  - 编码器不生成 indefinite-length；`decode_deterministic` / `validate_deterministic` 拒绝非最短头、不定长、乱序和重复键。
- 流式不定长解析：
  - `StreamDecoder` 接受任意分片，支持跨字节/跨分片头部和载荷重组。
  - 支持嵌套 indefinite array/map，以及 indefinite byte/text chunk 重组。
  - 字符串分块必须与根主类型一致，且块不能是嵌套 indefinite 字符串。
  - `Limits` 控制最大深度、元素/块数量、字符串长度和流缓冲区/文档字节上限。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

库和测试均使用 `-Wall -Wextra -Wconversion -Wpedantic -Werror`。测试包含 RFC 8949 Appendix A 向量、全部 65536 个 binary16 位模式（有限值与无穷验证往返，NaN 验证解码）、half 次正规/边界/舍入、非最短编码拒绝、Map 重复键/乱序以及逐字节和自定义分片的 indefinite 重组。

## 快速使用

```cpp
#include "cbor/cbor.hpp"

using namespace cbor;

Map entries;
entries.push_back(MapEntry{Value::unsigned_integer(1), Value::text("ok")});
entries.push_back(MapEntry{Value::text("ratio"), Value::float64(1.5)});

Value document = Value::map(std::move(entries));
std::vector<std::uint8_t> wire = encode(document); // 确定性输出

Value decoded = decode(wire);
Value canonical = decode_deterministic(wire); // 严格校验并返回值

Value boundary = Value::negative_integer(std::numeric_limits<std::uint64_t>::max());
// boundary 表示 -2^64，encode(boundary) == 3bffffffffffffffff
```

分片流式解析：

```cpp
StreamDecoder decoder(Limits{}, /*strict_deterministic=*/false);
for (const auto& fragment : fragments) {
    decoder.feed(fragment);
}
Value result;
if (decoder.try_decode(result)) {
    decoder.finish();
}
```

接入现有 CMake 工程时，链接 `cbor` 目标即可；其 `include/` 目录通过 `PUBLIC` include path 传递。

## 错误处理

所有格式、UTF-8、深度、资源上限和确定性错误均抛出 `cbor::CborError`，可通过 `code()` 获取 `ErrorCode`，通过 `offset()` 获取已识别的输入偏移。`is_deterministic` 提供不抛异常的布尔校验入口。
