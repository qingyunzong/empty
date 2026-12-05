# capnp_lite — 可嵌入的 C++17 Cap'n Proto 多段消息内核

零第三方依赖、header-only 的 Cap'n Proto 线格式实现，面向超低延迟 RPC
与共享内存 IPC。读取路径直接在原始消息缓冲区上寻址，不发生整消息拷贝。

## 目录

- `include/capnp_lite/frame.hpp` — 标准帧头 `N-1 + 段长表 + 64 位对齐填充`
- `include/capnp_lite/pointer.hpp` — Struct / List / Far / Null 四类 64 位小端指针
- `include/capnp_lite/core.hpp` — 多段寻址、单跳/双跳 Far Pointer、着陆垫与边界校验
- `include/capnp_lite/reader.hpp` — 零拷贝 `StructReader` / `ListReader` / `MessageReader`
- `include/capnp_lite/builder.hpp` — 多段 Arena 构建器、自动 Far 链接、字段/列表写入
- `include/capnp_lite/traversal.hpp` — 共享 Traversal Limit 与递归深度限制
- `tests/test_capnp_lite.cpp` — 线格式、跨段 Far、Composite、演化与攻击样本测试

## 线格式

### 帧头

```
u32  segmentCount - 1
u32  segment_0_size_in_words
u32  segment_1_size_in_words
...
pad  to 8-byte boundary
segment data (each word little-endian)
```

`parseFrame()` 对段数、段长表、对齐填充和每段字节范围做溢出安全校验；
`buildFrame()` 生成可跨进程/跨语言传输的标准帧。

### 指针

- Struct：30 位有符号字偏移（相对指针字的下一个字）+ 16 位数据段字数 + 16 位指针段数。
- List：30 位有符号字偏移 + 3 位元素尺寸 + 29 位元素个数。
- List 元素尺寸代码 0..7：`Void / Bit / Byte / 2B / 4B / 8B / 16B / Composite`。
  Bit 元素按 LSB-first 跨字打包。
- Composite List：指针指向一个 Tag Word；Tag 是偏移为 0 的 Struct Pointer，
  其 data/pointer 字数描述每个内联元素。元素存储为
  `1 + count * (elementDataWords + elementPointerWords)` 个字。
- Far：`B=0` 为单字着陆垫，垫字内的普通指针以垫字为偏移基准；
  `B=1` 为双字着陆垫，word 0 是直接指向对象体的单跳 Far，word 1 是偏移为 0 的
  Struct/List Tag。单跳垫内禁止再出现 Far，双跳 word 0 必须是 `B=0`。
- Null：全零指针字。

### 零拷贝与 Schema 演化

数据字段采用 XOR 默认值编码：`stored = value ^ default`。因此：

- 零初始化的数据段直接读出 Schema 默认值；
- 旧消息字段缺失（数据段更短）时，缺失字按 0 读取，再 XOR 默认值；
- 新消息数据段更长时，读取方只按 Schema 位偏移取字段，额外字被安全忽略；
- 指针段按序号访问，缺失指针槽读作 null。

`StructReader::getUInt/getInt/getBool/getFloat32/getFloat64` 均通过
`StructReader::readBits()` 做跨字位提取，不会越出已验证的数据段。

## 安全模型

- **递归深度**：`TraversalLimits::maxDepth` 默认 64；每跨一次指针 +1。
- **总遍历预算**：`TraversalLimits::maxWords` 默认 8 Mi words（64 MiB），
  每次解引用结构体/列表都按目标占用字数扣减。预算由整棵读取树共享且不做
  记忆化：同一区域被多个指针重复引用会重复扣减，从而阻断指数级放大炸弹。
- **边界**：段 id、指针落点、对象体长度、List 足迹、Composite Tag、Far
  着陆垫、双跳目标、元素索引全部做无溢出算术与范围检查。
- **环路**：Far 链不成环（禁止垫内 Far 递归）；普通指针环由深度上限截断，
  即使对象字数为 0 也不会死循环。
- **全量校验**：`MessageReader::validate()` 用独立预算递归验证所有可达指针。

所有错误抛出 `capnp_lite::ValidationError`，携带 `ErrorCode` 与可读消息。

## 使用示例

```cpp
#include "capnp_lite/capnp_lite.hpp"

capnp_lite::MessageBuilder builder(/*segmentWords=*/4096);
capnp_lite::StructBuilder root =
    capnp_lite::initRootStruct(builder, 2, 1);

// 字段 0：bit 0 起 32 位，Schema 默认值 42。
root.setUInt(0, 32, 42, 1234);
// 字段 1：bit 32 起 16 位，Schema 默认值 7。
root.setUInt(32, 16, 7, 99);

capnp_lite::ListBuilder list =
    root.initListField(0, capnp_lite::ElementSize::FourBytes, 8);
for (std::uint32_t i = 0; i < 8; ++i) {
  list.setUInt(i, i * 10);
}

std::vector<std::uint8_t> frame = builder.finish();

capnp_lite::TraversalLimits limits;
limits.maxWords = 1u << 20;   // 可调预算
limits.maxDepth = 64;         // 默认 64 层
capnp_lite::MessageReader reader(frame.data(), frame.size(), limits);
capnp_lite::StructReader value = reader.root();
value.getUInt(0, 32, 42);
capnp_lite::ListReader items = value.getListField(0);
```

构建器在段满时自动开新段，并在跨段链接时生成单跳 Far；当目标段无法容纳
着陆垫时回退为双跳 Far。也可用 `LinkMode::SingleFar/DoubleFar` 显式要求，
或使用 `putFarPointer` / `putDoubleFarStructPad` / `putDoubleFarListPad`
精确构造着陆垫。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

库以 `INTERFACE` target 暴露，并强制
`-Wall -Wextra -Wconversion -Werror`。测试覆盖跨 3 段的单跳/双跳 Far
（Struct 与 Composite List）、8 种 List 元素尺寸、Composite Tag、
XOR 默认值演化、越界/畸形输入、指针环与两类放大炸弹的精确预算拦截。
