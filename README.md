# UDIF 块映射与 ADC 解码内核

纯 C++17 标准库实现的可嵌入 Apple UDIF 风格只读镜像解析内核，面向存储虚拟化
只读卷挂载组件。无第三方依赖，公开 API 全部 `noexcept`，以 `udif::Status` 报告
错误，避免静默数据损坏。

## 组件

- `include/udif/udif.hpp`：公开接口、二进制格式常量与文档。
- `src/udif.cpp`：CRC32、ADC 解压、`koly`/`mish` 校验、块映射与随机读。
- `tests/test_udif.cpp`：镜像构造器、参考 ADC 编码器与单元测试。

## 磁盘格式

所有多字节整数均为大端。

### `koly` 尾描述符（镜像末尾 512 字节）

| 偏移 | 长度 | 字段 |
| ---: | ---: | --- |
| 0 | 4 | 魔数 `0x6B6F6C79` (`koly`) |
| 4 | 4 | 版本，必须为 4 |
| 8 | 4 | 头长，必须为 512 |
| 12 | 8 | 数据分叉绝对偏移 |
| 20 | 8 | 数据分叉长度 |
| 28 | 4 | 资源分叉偏移/长度，必须为 0 |
| 44 | 8 | 逻辑 512 字节扇区数 |
| 52 | 8 | `mish` BLKX 表绝对偏移 |
| 60 | 8 | `mish` 表长度 |
| 68 | 4 | 数据分叉 CRC32 |
| 72 | 4 | `mish` 表 CRC32 |
| 508 | 4 | 尾描述符前 508 字节 CRC32 |

### `mish` BLKX 表

32 字节头（魔数 `0x6D697368`、版本 1、扇区数、数据分叉锚点、条目数），随后是
连续的 40 字节 `BLKXChunkEntry`，最后以 4 字节 `0xFFFFFFFF` 终止。每个条目包含
类型、起始扇区、扇区数、相对数据分叉锚点的载荷偏移与载荷长度。

支持条目类型：

- `0x00000000` 全零块
- `0x00000001` 原始未压缩块（载荷长度必须等于扇区字节数）
- `0x00000002` 零填充注释区（读为零）
- `0x80000004` ADC 压缩块
- `0xFFFFFFFF` 终止符

解析时强制逻辑扇区单调、不重叠；条目间隙按隐式零区处理。RAW/ADC 载荷的相对
偏移与长度必须完全落在数据分叉内，ADC 块在打开时立即完整解码并核对输出大小。

## ADC 线格式

- bit 7 为 1：字面量，数量 `(op & 0x7F) + 1`，范围 1..128。
- bit 6 为 1：长匹配，长度 `(op & 0x3F) + 4`，范围 4..67，随后 16 位大端偏移。
- 其余：短匹配，长度 `((op >> 3) & 7) + 3`，范围 3..10；bit 2 保留必须为 0；
  10 位跨字节偏移 `((op & 3) << 8) | next`，范围 1..1023。

匹配按字节拷贝，天然支持重叠回溯（长度大于偏移时形成 RLE 展开）。解压全程拦截
输入截断、零/越界回溯、输出溢出与最终尺寸不符。

## 随机读

`Image::read(offset, size, dst)` 先做整体范围检查，再以 `std::upper_bound` 二分
定位当前字节所属块，逐段拼接；跨块、非对齐以及跨越隐式零间隙的读取对调用方完全
透明。RAW 块零拷贝指向源缓冲，ADC 块使用打开时解码得到的连续存储。

## 缓冲抽象

内核只依赖 `udif::IReadOnlyBuffer`：

```cpp
class IReadOnlyBuffer {
public:
    virtual ~IReadOnlyBuffer() = default;
    virtual uint64_t size() const noexcept = 0;
    virtual bool readAt(uint64_t offset, size_t size, void* dst) const noexcept = 0;
};
```

内置 `udif::BufferView` 用于连续内存。含 RAW/ADC 载荷的镜像需要连续源缓冲以获得
零拷贝指针；仅含零/注释块的镜像可由任意 `IReadOnlyBuffer` 提供。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试构造全零、原始、ADC（含重叠回溯）、隐式零间隙与损坏 `koly`/`mish` 镜像，
并通过全量顺序读、数千次确定性随机非对齐读与明文逐字节核验。
