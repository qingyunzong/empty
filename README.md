# flac_verify

只读、纯 C++20 标准库实现的 FLAC 元数据与帧边界核验库。输入以
`std::span<const std::byte>` 传入，库不持有、不拷贝、不修改被检数据，
所有内存增长都受 `Options` 中的硬性配额约束。

## 校验范围

元数据块链
- `fLaC` 标记与块头边界；块声明长度越过流尾即判 `block_length_out_of_bounds`。
- 首块必须是 STREAMINFO，重复 STREAMINFO、重复单例块（SEEKTABLE、
  VORBIS_COMMENT、CUESHEET）分别报错。
- 末块标志全程未置位判 `no_last_metadata_flag`，杜绝扫描冲入音频区。
- 块类型 127 为非法；保留类型 7..126 默认宽容、可由
  `reject_reserved_block_types` 切换为拒绝。
- STREAMINFO 全字段（块尺寸上下界、帧率、声道、位深、36 位总采样数）。
- APPLICATION / VORBIS_COMMENT / CUESHEET / PICTURE 的内部长度自洽性。

SEEKTABLE
- 表长必须是 18 的正整数倍。
- 占位条目要求采样号与帧偏移同时为 `0xFFFFFFFFFFFFFFFF` 且帧数为 0。
- 非占位采样号严格递增，重复或回退即判
  `seekpoint_sample_not_increasing`。
- 帧偏移必须落在音频区且不越过文件尾；可选核对目标位置的帧同步字
  （`verify_seekpoint_sync`，默认开启）。

音频帧头
- 14 位同步码与固定位（`0xFFF8`/`0xFFF9`），保留位必须为 0。
- 严格 coded UTF-8 帧号/采样号：拒绝截断、超长编码与 UTF-16 代理区，
      值域限定 36 位。
- 块尺寸/采样率/声道分配/位深字段码合法性，含 8/16 位扩展字段的有界读取。
- 帧头 CRC-8（多项式 0x07，初值 0），CRC 表为 `constexpr` 生成，无初始化竞争。
- 帧号严格递增（固定块尺寸 0,1,2,...；可变块尺寸严格单调），可配置开关。
- 累计采样数 64 位溢出检测，并与 STREAMINFO 总采样数交叉核对。
- 失同步后按同步字 + CRC 双重判据重同步，载荷中的伪同步字不会被误认成帧。

## 使用

```cpp
#include "flac_verify/flac_verify.hpp"

std::span<const std::byte> input = /* 外部 FLAC 字节流 */;
flac_verify::Options options;          // 全部项均有安全默认值
flac_verify::Report report = flac_verify::verify(input, options);

if (!report.valid) {
    const auto* e = report.first_error();
    // e->code / e->offset 定位首个畸形结构
}
```

流式逐帧入口 `scan_frames` 通过回调输出每个有效帧头，适合只关心帧边界、
不希望保留全部记录的嵌入场景：

```cpp
auto scan = flac_verify::scan_frames(data, audio_start, stream_info, options,
    [](const flac_verify::FrameInfo& f) { /* ... */ });
```

## 保证

- 工作内存：默认配额（块/帧/寻址点各 150,000 条）下最坏报告存储约
  12.6 MiB，低于 16 MiB；输入本身零拷贝。
- 并发：无 mutable 全局/静态状态，CRC 表为编译期常量；同一不可变缓冲可被
  任意线程同时核验（ThreadSanitizer 验证无竞争）。
- 安全：全部读取经边界检查，20,000 条随机畸形流在 AddressSanitizer +
  UBSan 下无越界、无未定义行为、无崩溃。
- 性能（Release, `-O2`）：100,000 个元数据块 + 100,000 个帧头的合成流，
  25 轮最佳约 0.007 s、均值约 0.009 s，预算 0.07 s。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure # 42 项单元测试
./build/flac_verify_bench                  # 性能与内存基准
```

库目标 `flac_verify` 是静态库，仅暴露 `include/` 下的一个公共头，可直接
`add_subdirectory` 嵌入现有工程。
