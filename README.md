# F2FS Read-only Inspection Parser

可嵌入的 C++20 只读 F2FS 元数据解析库。库不拥有镜像、不执行写入，只依赖 `f2fsro::RandomReader` 抽象随机读取接口，适合容器化巡检服务和不可信镜像分析场景。

## 能力

- 校验主/备超级块一致性，识别截断、几何溢出和不支持的块大小。
- 扫描 CP Pack 双槽位，验证 CP magic、CRC32、变长 payload 和元数据区域边界。
- 当一个 CP 槽损坏时自动回退另一槽；双槽均有效时选择更高 checkpoint version。
- 合并主 NAT 与 CP NAT journal，重建完整 NAT 视图，并检测保留区地址、越界地址和 nid 环路。
- 重建 SIT 有效块计数和 120 字节位图，检查计数/位图一致性及 SSA 孤立摘要页。
- 所有外部输入先做偏移、长度、乘法和区域重叠检查，畸形镜像返回 `f2fsro::ErrorCode` 而不是异常或越界访问。

## 集成

```cpp
#include "f2fs_readonly/parser.h"

class ImageReader final : public f2fsro::RandomReader {
public:
    std::error_code read(uint64_t offset, std::span<std::byte> dst) override;
    uint64_t size() const noexcept override;
};

ImageReader reader;
f2fsro::Parser parser;
if (const auto code = parser.parse(reader); code != f2fsro::ErrorCode::Ok) {
    const auto& error = parser.error();
    // error.code / offset / block / index / detail 可直接写入巡检报告。
    return;
}

const auto& image = parser.image();
const auto& nat = parser.nat();
const auto& sit = parser.sit();
```

`ParseOptions::metadata_heap_budget` 默认 16 MiB。解析器只把 NAT/SIT 视图计入该预算，块读取 scratch 和调用方 reader 的缓存不计入。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

cmake -S . -B build-asan -DF2FSRO_ASAN_UBSAN=ON
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-asan --output-on-failure

./build/tests/f2fsro_benchmark
```

当前环境的 LSan 在线程挂接上受限（`Could not attach to thread`），因此 CI 命令显式关闭 LSan；ASan/UBSan 仍完整启用。库内分配均由 `std::vector` RAII 管理，错误路径也会释放已分配视图。

## 本地基准结果

最近一次 Release 测量（128 MiB 合成镜像，单线程，32 次取中位数）：

- 解析耗时：约 0.18–0.65 ms，远低于 120 ms。
- NAT/SIT 视图堆内存：407,552 字节，约 0.39 MiB，低于 16 MiB。
- 随机字节变异 Fuzz 与 ASan/UBSan：零崩溃、零内存错误、零 UB 报告。

## 主要文件

- `include/f2fs_readonly/reader.h`：抽象随机读取接口。
- `include/f2fs_readonly/parser.h`：公共错误码、选项、视图和解析器 API。
- `src/parser.cpp`：CP/NAT/SIT/SSA 有界解析与一致性检查。
- `tests/fuzz_random.cpp`：随机字节变异与截断 Fuzz。
- `tests/benchmark.cpp`：128 MiB 延迟和堆预算基准。
