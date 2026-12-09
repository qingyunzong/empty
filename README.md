# ITSS/ITSF-ITSP 只读核验库

面向内容安全审查网关的 C++20 只读解析核验组件，用于检查 Microsoft ITSS 容器（典型为 HTML Help `.chm` 的 `ITSF` 外层与 `ITSP` 目录）。库不执行 LZX 解压、不提取文件内容，只对不可变字节跨度做有界解析和结构闭合验证，适合在解压或归档投递前拦截畸形目录、环、越界和重叠块表。

## 核验范围

- `ITSF` 主头、版本、头长度、两个 64 位头节区描述符和 `ContentOffset`。
- Header Section 0 的固定常量、保留字段以及文件大小闭合。
- `ITSP` 目录头、块大小、quickref 密度、树深度、根 PMGI、首/末 PMGL、总块数和“头长 + 块数 × 块大小 = 目录节长度”。
- 按物理块号定位 `PMGL`/`PMGI` 槽位，所有整数读取和区间判断均带边界检查。
- PMGL 项的 UTF-8 名称以及 section/offset/length 三个 7-bit 大端变长整数；解码器使用 64 位 checked shift，拒绝截断、超宽和超过 10 字节的编码。
- PMGL `previous/next` 链表：哨兵、块号范围、双向一致性、首末端点、自指、多块环、不可达块和完整闭合。
- PMGI 索引树：根引用、子块类型、子块边界、父子关系、重复父节点、自指/环、所有 PMGI 可达以及每个 PMGL 恰好被索引叶子引用一次。
- QuickRef 尾部 WORD 计数和采样偏移：按密度计算步长，逐项核对 checkpoint 是否准确指向第 `k*n` 个条目。
- 0 号未压缩内容节中目录对象的绝对字节区间与对象间重叠。
- `ResetTable` 版本、条目大小、头长、块数、未压缩/压缩长度、块长、40 字节头 + `u64` 偏移数组总长度、块数与 `ceil(uncompressed/block)` 一致性。
- ResetTable 偏移必须从 0 开始、严格递增且不超过压缩流长度；关联 `::DataSpace/Storage/MSCompressed/Content` 的长度，并检查压缩节目录项不越过 ResetTable 声明的未压缩长度。
- 所有解析状态均为调用栈局部对象；`verify(std::span<const uint8_t>, Options)` 无可变全局状态，可被多线程并发调用。

## 目录结构

- `include/itss/itss_verifier.hpp`：公共 C++20 API、报告和选项。
- `src/itss_verifier.cpp`：有界解析、图遍历、QuickRef 与 ResetTable 核验。
- `tools/itss_verify.cpp`：命令行只读检查工具，支持文本和 `--json`。
- `tests/test_itss.cpp`：确定性合法 ITSS 夹具、20 类精确变异、16 线程共享读取和并发破坏压测。
- `CMakeLists.txt`：静态库、CLI、CTest 和可选 Sanitizer。

## 嵌入调用

```cpp
#include <itss/itss_verifier.hpp>

void inspect(std::span<const std::uint8_t> archive_bytes) {
    itss::Options options; // 默认启用全部严格检查和资源上限
    const itss::Report report = itss::verify(archive_bytes, options);

    if (!report.valid) {
        const itss::Issue& issue = report.issues.front();
        // issue.code / issue.offset / issue.value / issue.message
        gateway_reject(report.diagnostic());
        return;
    }

    for (const itss::DirectoryEntry& entry : report.entries) {
        // PMGL: entry.name/section/offset/length
        // PMGI: entry.name/child_block
    }
    for (const itss::ResetTableInfo& table : report.reset_tables) {
        // table.block_offsets 已完成单调、边界和长度闭合检查
    }
}
```

已有文件路径时可直接使用 `itss::verify_file(path, options)`。CMake 嵌入方式：

```cmake
add_subdirectory(vendor/itss-verifier)
target_link_libraries(content_gateway PRIVATE itss::verifier)
```

安装后也可链接 `itss::verifier` 目标，并包含 `include/itss/itss_verifier.hpp`。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/itss_verify /path/to/archive.chm
./build/itss_verify --json /path/to/archive.chm
```

测试内置一个合法的三区块 ITSS 夹具（两个 PMGL、一个 PMGI、QuickRef 和 ResetTable），并变异覆盖：

- ITSF/ITSP 头长度和节越界；
- PMGL 自指、双块环、无效链接和端点不闭合；
- ENCINT 超长连续字节导致的移位溢出；
- QuickRef 计数和 WORD 偏移错位；
- PMGI 自环、子块越界和重复父节点；
- ResetTable 头字段、长度、计数、偏移反向/重叠和越界；
- 截断输入与随机破坏。

## 消毒构建与并发压测

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DITSS_ENABLE_SANITIZERS=ON
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0:halt_on_error=1 \
UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
ITSS_STRESS_ROUNDS=128 ./build-asan/itss_tests
```

默认 CTest 中的压测使用 8 个工作线程和多份变异语料；设置 `ITSS_STRESS_ROUNDS` 可提高轮次。测试还包含 16 个线程各 100 次共享同一不可变夹具的并发读取。

本仓库开发验证中，普通构建 CTest 通过；ASan+UBSan 下约 3 万次并发/变异核验以及 10 万次随机输入模糊运行均无越界或未定义行为，GCC `-fanalyzer` 对库、CLI 和测试零告警。当前沙箱的 seccomp/ptrace 策略会阻止 LSan 挂起线程，因此 LSan 不能在该容器内初始化；代码全部使用 RAII/标准容器，并用 `malloc/free` 计数预加载器对照 `iostream` 基线确认 CLI 处理真实 CHM 后无额外分配驻留。

## 安全边界

- 库只读取调用方提供的内存或文件，不修改输入，不访问网络，不创建子进程。
- 默认限制输入大小、块数、条目数、名称长度和 ResetTable 块数；网关可按业务调整 `Options`。
- 报告中的结构化错误码适合网关策略映射；`diagnostic()` 仅用于日志展示。
- 本库验证容器结构和 ResetTable 边界，不替代 LZX 解压、解压后资源校验或杀毒引擎。
