# Sprintz C++17 列存编解码内核

零第三方依赖的嵌入式 Sprintz 风格整数时序压缩内核，支持 `int16_t`、`int32_t`
单序列以及 `[row][column]` 多列交错布局。实现包含自适应 FIRE 预测、纯一阶差分
模式、ZigZag 映射、8 采样微块定宽打包、全局零游程折叠、检查点目录和区间随机解码。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure
./build/sprintz_bench
```

`sprintz` 是静态库（生成 `libsprintz.a`），公共头文件为
`include/sprintz/sprintz.hpp`。测试程序
`sprintz_tests` 不依赖 GoogleTest 等外部框架；基准程序 `sprintz_bench` 会验证
百万点往返并输出吞吐和压缩比。

## 单序列 API

```cpp
#include <sprintz/sprintz.hpp>

std::vector<int32_t> samples = /* 按时间升序 */;

sprintz::Options options;
options.predictor = sprintz::PredictorKind::Fire;       // 或 Delta
options.checkpoint_microblocks = 16;                    // 每 16 个微块一个检查点

std::vector<uint8_t> packet = sprintz::encode<int32_t>(samples, options);
std::vector<int32_t> restored = sprintz::decode<int32_t>(packet);

// 只解码第 [begin, end) 行；通过检查点定位，不需要解压整个帧。
std::vector<int32_t> slice =
    sprintz::decode_range<int32_t>(packet, /*begin_row=*/1000, /*end_row=*/2000);
```

也提供 `std::vector` 重载、`inspect_frame()` 元数据检查，以及带指针和长度的
嵌入式入口。

## 多列交错布局

输入布局为 `values[row * columns + column]`。编码器按列以 stride=`columns`
读取，每列生成独立 Sprintz 帧，并写入 `SPZC` 列束目录：

```cpp
std::vector<int16_t> interleaved(rows * columns);
std::vector<uint8_t> bundle =
    sprintz::encode_interleaved<int16_t>(interleaved.data(), rows, columns, options);

std::vector<int16_t> all_columns = sprintz::decode_interleaved<int16_t>(bundle);
std::vector<int16_t> one_column =
    sprintz::decode_interleaved_column_range<int16_t>(bundle, column, begin, end);
std::vector<int16_t> row_range =
    sprintz::decode_interleaved_rows<int16_t>(bundle, begin, end);
```

## 线格式要点

- `SPZ1` 帧头为 24 字节小端结构，包含版本、样本类型、预测模式、样本数、
  检查点微块数和检查点数量。
- 检查点目录位于帧头之后；每个条目保存组偏移、零游程前缀、预测器基值、
  上一样本和自适应移位。`int16` 条目为 17 字节，`int32` 条目为 21 字节。
- 每个微块包含 8 个采样；普通数据块以最大 ZigZag 有效位宽 `b` 作为单字节头，
  后跟 `8*b` 个紧凑位。最后一个不足 8 个采样的微块使用 `FE b count` 扩展头。
- 连续 `b == 0` 的微块在整个帧内折叠为一个 `00 + u32 count` 零游程记录，
  不会逐微块落盘。
- 位打包采用 LSB-first 连续位布局，值之间无填充；字级批量打包/解包避免逐比特
  分配。
- `SPZC` 列束包含 24 字节外层头和每列 `u64 offset + u64 length` 目录，
  目录后拼接各列的 `SPZ1` 帧。

## 校验与测试覆盖

解码器对以下坏包抛出 `sprintz::SprintzError`：

- 魔数、版本、类型、预测模式、保留字段和头长度非法；
- 码流截断、目录越界、记录载荷不足；
- 位宽为 0、超过 64 或超过声明类型的安全残差宽度（`int16` 为 18，
  `int32` 为 34）；
- 零游程计数为 0、超过剩余微块数，或检查点游程映射不一致；
- 解码值超出目标有符号类型范围、区间越界或尾部存在多余字节。

测试覆盖阶跃、周期正弦量化、恒定平台、全范围随机噪声，以及 `0..1025`
附近的边界长度；两种类型、FIRE/Delta、检查点密度 `1/2/16` 均验证无损往返
和大量随机切片等价。多列交错布局验证整束往返、单列区间和交错行区间；
坏包测试覆盖截断、单字节变异、非法位宽、游程溢出、类型错配和检查点偏移破坏。

本机 Release 冒烟基准中，编解码热路径通常处于约 150 MB/s 至 1.5 GB/s
量级；恒定平台的解码可超过 1 GB/s，小切片定位可达数十万至百万次调用/秒。
具体数值随 CPU 负载、编译选项和数据相关性变化。
