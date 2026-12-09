# ebml-guard

`ebml-guard` 是一个 C++20、只读、无第三方依赖的 EBML / Matroska 骨架核验库，面向多媒体入库网关的外部提交审核。它不解析或解码音视频帧内容，只核验 VINT、元素边界、容器作用域、嵌套深度、Matroska 骨架和 SeekHead 索引图。

## 防护目标

| 外部提交攻击 | 库内处理 |
| --- | --- |
| 全零首字节或非法 VINT marker | `vint_width(0)==0` 立即返回 `InvalidVintZero`，不会猜测宽度或继续越界读取 |
| VINT/元素长度越界 | 所有头部读取都受当前作用域剩余字节限制；已知尺寸必须满足 `header_end + size <= scope_end` |
| 未知长度哨兵越过父容器 | 未知尺寸不参与 `cursor + size` 运算，而是绑定到外层作用域上界；Matroska 仅允许 `Segment`、`Cluster` 使用未知尺寸 |
| Cluster/容器深层嵌套 | 使用显式 `std::vector<Frame>` 迭代扫描，默认深度上限 128，硬上限 1024，不使用递归下降 |
| SeekHead 指回前部或交叉引用 | 主扫描不跟随索引；第二遍有界审计校验偏移、目标 ID 和顶层边界，并用迭代 DFS 检测 SeekHead 引用环 |
| 高并发畸形输入 | 无全局可变解析状态、无输入拷贝；每次调用只使用栈上/局部 RAII 状态，可被多线程并发调用 |

## 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

构建产物包括：

- `ebml_guard`：静态库，公开头文件为 `include/ebml_guard/ebml_guard.hpp`
- `ebml_guard_cli`：只读文件核验命令，使用 `mmap(PROT_READ, MAP_PRIVATE)` 读取文件
- `test_ebml_guard`：25 组单元/攻击/并发/变异 smoke 检查
- `bench_ebml_guard`：单核结构扫描基准

CLI 示例：

```bash
./build/ebml_guard_cli submitted.mkv
./build/ebml_guard_cli raw-ebml.bin --generic
./build/ebml_guard_cli submitted.mkv --max-depth 96 --max-seek-heads 2
```

合法文件返回 `0` 并输出 `ACCEPT`；核验失败返回 `1`，输出错误码、精确偏移和深度；参数或文件读取错误返回 `2`。

## 嵌入调用

```cpp
#include <ebml_guard/ebml_guard.hpp>

#include <cstdint>
#include <span>
#include <vector>

void audit(const std::vector<std::uint8_t>& bytes) {
    ebmlguard::Limits limits;
    limits.profile = ebmlguard::Profile::MatroskaSkeleton;

    const ebmlguard::Report report =
        ebmlguard::validate(std::span<const std::uint8_t>(bytes), limits);

    if (!report.valid) {
        // report.code / report.offset / report.depth / report.message
        reject_or_quarantine(report);
        return;
    }

    // report.stats.element_headers / master_elements / seek_entries ...
    accept_to_ingestion_pipeline();
}
```

也提供指针+长度和 `std::span<const std::byte>` 重载。调用期间输入缓冲区必须保持有效；函数返回后不保留指针。

`Profile::GenericEbml` 只执行通用 EBML VINT、边界、深度和显式栈核验，不强制 Matroska DocType/Segment/SeekHead 规则。默认 `Profile::MatroskaSkeleton` 要求首元素为 `0x1A45DFA3`、存在受支持的 Matroska/WebM `DocType` 和一个 `Segment`，并审计 SeekHead。

## 资源与性能

- 解析器不按输入大小分配数组或复制输入；热路径只推进只读游标并跳过已界定的载荷。
- 辅助内存为 `O(max_depth + max_seek_heads)`。默认配置下树栈约为数 KB；深度和 SeekHead 数量均有硬上限，远低于 16 MiB 工作内存预算。
- Release 基准：

```bash
./build/bench_ebml_guard --dense --mb 64 --iterations 5
./build/bench_ebml_guard --clusters --mb 64 --iterations 5
```

稠密模式构造 64 MiB、约 3355 万个两字节最小 `Void` 记录，是表头密度极高的保守路径；在当前容器 Release 构建中最佳吞吐超过 600 MB/s（多次复测约 656–773 MB/s，受共享主机调度影响）。真实 Cluster/Block 骨架因载荷按声明边界跳过，吞吐显著更高。

已使用 GCC 15、CMake 4、C++20 验证；单元测试同时通过 ASan+UBSan 和 ThreadSanitizer 构建。

## 范围说明

该库定位为入库网关的结构安全核验层，不实现完整 Matroska Schema 基数、编码格式语义或 Block 帧解析。对于通过结构核验但后续需要解码的文件，网关仍应在独立的资源与超时限制下调用成熟媒体解析器。
