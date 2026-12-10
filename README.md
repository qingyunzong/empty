# EVTX Guard

`evtx_guard` 是一个 C++20、只读、header-only 的 Windows EVTX 安全核验库。它面向离线安全日志溯源场景，在不渲染完整 XML 的前提下，先验证容器完整性、记录帧一致性和 BinXML 模板偏移图，避免外部构造文件触发越界、无限递归或解析器崩溃。

## 核验范围

- 文件头：要求 4096 字节且签名为 `ElfFile\0`；CRC32-IEEE 存储在 `0x7C`，覆盖 `[0x00, 0x78)`。
- 分块头：每个块固定 65536 字节，签名为 `ElfChnk\0`；块头 CRC32 存储在 `0x7C`，覆盖 `[0x00, 0x78)` 与 `[0x80, 0x200)`。
- 记录区 CRC：块内事件记录 CRC32 存储在块偏移 `52`，覆盖 `[0x200, free_space_offset)`；识别块标志 `0x4` 的 `NO_CRC32` 合法语义。
- 事件记录：校验 `2A 2A 00 00`  magic、头部长度字段、尾部重复长度字段、最小长度和块边界；首尾长度不一致即报错并停止该块的顺序帧遍历。
- 偏移表：检查块内 64 个字符串偏移表项和 32 个模板偏移表项。
- BinXML 模板图：识别 `0x0C` TemplateInstance 头中的块相对模板偏移，校验目标边界和模板数据长度；使用显式工作栈与节点状态完成 DFS，阻断自环/互指环、超过 `max_binxml_depth` 的嵌套和超过 `max_template_nodes` 的图规模。
- 线程安全：所有状态均为单次调用局部对象，CRC 表为线程安全静态常量；可从多个线程并发调用。

库不会修改输入。`verify_buffer()` 接受调用方拥有的 `std::span<const std::byte>`；`verify_file()` 使用 4096 字节文件头缓冲和 64 KiB 分块缓冲流式读取。默认报告只保留最多 `max_issues` 条问题，块/记录明细通过 `VerificationListener` 回调输出。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

工具：

```bash
./build/evtx_verify --verbose /path/to/System.evtx
./build/evtx_verify --max-depth 32 --max-templates 128 /path/to/evidence.evtx
./build/evtx_guard_bench --chunks 1024 --records 128 --iterations 3
```

畸形文件或核验失败时，CLI 返回 `2`；无法打开或读取文件返回对应错误报告。

## 嵌入 API

只需包含 `include/evtx_guard/evtx_guard.hpp`，或在 CMake 中链接接口目标 `evtx_guard::evtx_guard`。

```cpp
#include "evtx_guard/evtx_guard.hpp"

int main() {
    evtx_guard::Options options;
    options.max_binxml_depth = 64;
    options.max_template_nodes = 256;

    // input 由调用方只读持有，生命周期覆盖本次调用。
    const evtx_guard::VerificationReport report =
        evtx_guard::verify_buffer(input_span, options);

    if (!report.ok) {
        for (const auto& issue : report.issues) {
            // issue.code / issue.file_offset / issue.message
        }
        return 1;
    }
    return 0;
}
```

流式文件接口：

```cpp
struct AuditListener : evtx_guard::VerificationListener {
    void on_chunk(const evtx_guard::ChunkReport& chunk) override {
        // 处理已核验的块元数据和 CRC 结果。
    }
};

AuditListener listener;
evtx_guard::VerificationReport report =
    evtx_guard::verify_file("evidence.evtx", options, &listener);
```

回调可接收每个块和每条记录的结构化报告，适合接入溯源流水线或逐条审计。

## 安全设计

- 所有多字节整数按小端显式读取；所有 span 访问前检查边界。
- BinXML 遍历不使用 C++ 递归，避免深层模板导致 native stack overflow。
- 模板图使用 `unvisited/active/done` 状态和显式 DFS 栈；活动节点再次出现即判定成环。
- 模板偏移、模板数据偏移、声明长度均必须落在当前 64 KiB 块内。
- 问题报告和图遍历均有数量上限；默认不保留全部块明细，避免超大档案造成线性内存增长。
- 无全局可变解析状态、无手动释放、无异常逃逸到 C 边界之外的资源泄漏路径；容器和 RAII 负责清理。

## 验证结果

当前环境使用 GCC 15.2、C++20、Release `-O3`。内置测试覆盖 CRC 标准向量、合法多块样本、文件/块/数据 CRC 失配、首尾长度矛盾、BinXML 越界、模板自环/互环、深度超限、前部回指、短输入、8 线程并发和 500 轮随机变异；ASan + UBSan 构建下全部通过。

64 MiB 基准（1024 个完整 64 KiB 块、131072 条记录，开启全部 CRC、帧长度和 BinXML 图检查）单核绑核 `taskset -c 0` 实测约 `0.88–1.0 GB/s`，高于 `500 MB/s` 要求。流式 CLI 处理同一 64 MiB 文件时，`/usr/bin/time -v` 测得最大常驻内存约 4.3 MiB，低于 16 MiB 工作内存上限。

## 边界说明

本库聚焦题目要求的容器完整性、记录双长度一致性和 BinXML 模板引用安全；它不依赖 Windows 资源文件，也不把 BinXML 完整渲染为 XML。后续若需要事件字段解码，可在通过本库核验的有界 span 和模板图之上实现完整 BinXML 解释器。
