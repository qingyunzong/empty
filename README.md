# webpguard

可嵌入的 C++20 只读 WebP RIFF 容器块校验与元数据提取库，面向图像安全前置
过滤场景。解析器在调用方提供的连续内存上单遍扫描，不修改输入、不进行任何
堆分配，单次扫描的额外堆开销为 0 字节（远低于 1 MiB 预算）。

## 接入方式

仅需两个文件，或通过 CMake 链接静态库目标 `webpguard`：

```cpp
#include "webpguard/webp_guard.hpp"

webpguard::ParseResult result =
    webpguard::parse_webp(buffer.data(), buffer.size());
if (!result) {
    reject(webpguard::parse_error_name(result.error), result.error_offset);
}
const auto& meta = result.metadata;
use(meta.canvas_width, meta.canvas_height, meta.frame_count, meta.loop_count);
```

`parse_webp` 标记为 `noexcept`，所有异常路径都通过 `ParseError` 枚举与
`error_offset` 返回，绝不向调用方抛出。

## 校验覆盖

- RIFF 信封：魔数、`WEBP` 表单类型、声明尺寸与缓冲区一致性、尾随字节。
- 块边界：块头/块体越界、ANMF 嵌套子块越界、奇数块长度缺失偶对齐填充字节。
- 互斥与重复：重复 `VP8 `/`VP8L`/`VP8X`/`ALPH`/`ANIM`，`VP8 ` 与 `VP8L`
  共存，`VP8X` 非首块，动画帧与顶层位流混用，重复 `ICCP`/`EXIF`/`XMP`。
- 固定结构：`VP8X`/`ANIM` 定长校验，`VP8X`/`ALPH`/`ANMF` 保留位清零。
- 几何溢出：画布宽高非零、64 位乘积检查与可配置像素上限，ANMF 帧矩形
  使用加法溢出检查并约束在画布内，位流尺寸与声明尺寸一致性。
- 动画：`ANIM`/`ANMF` 从属关系、帧数上限、每帧必须且只能含一个位流块。

非致命异常（如标志位不一致、尾随字节）记录在 `Metadata::warnings` 位掩码中，
严格性通过 `ParseOptions` 调整，默认配置为最严格的拒绝策略。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

消毒构建（ASan + UBSan）：

```sh
cmake -S . -B build-san -DWEBGUARD_ENABLE_ASAN=ON -DWEBGUARD_ENABLE_UBSAN=ON
cmake --build build-san -j
ctest --test-dir build-san --output-on-failure
```

测试目标：

- `webpguard_tests`：46 项单元断言，覆盖拒绝路径与元数据提取。
- `webpguard_no_alloc`：通过全局 `operator new` 插桩验证解析零堆分配。
- `webpguard_fuzz`：确定性变异驱动（支持 `LLVMFuzzerTestOneInput` 入口），
  同时以严格与放松配置扫描，可用 `webpguard_fuzz <迭代次数> [种子]` 加跑。

## 文件布局

- `include/webpguard/webp_guard.hpp`：公开 API、错误码、元数据结构。
- `src/webp_guard.cpp`：边界安全读取器与单遍块遍历实现。
- `tests/`：单元测试、零分配插桩测试、变异模糊驱动与样本构造夹具。
