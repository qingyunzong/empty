# ENIP/CPF 只读解析与核验库

`enip_validator` 是一个无动态内存、无全局可变状态的 C++20 头文件库，用于在 EtherNet/IP TCP 字节流和 UDP 数据报进入业务状态机之前完成边界与结构核验。

## 核验范围

- ENIP 24 字节封装头：逐字节大端解码，不依赖对齐、联合类型转换或对象重解释。
- 长度边界：拒绝大于 65511 字节的封装 `Length`，并核查完整帧是否落在输入 `span` 内。
- TCP 流：`validate_stream` 和 `validate_stream_fast` 返回已闭合帧数、消费字节数和首个错误偏移；尾部不足时返回 `need_more_data` 语义的未完成状态，不伪造错误。
- UDP 数据报：`parse_datagram` 拒绝截断数据报和封装帧之后的尾随字节。
- CPF 闭合：逐项核查 `Type ID`、`Length` 和变长数据的累加尺寸，拒绝截断项、项数不闭合和未消费尾字节。
- SendRRData/SendUnitData：按 32 位接口句柄和 16 位超时参数的固定 6 字节前缀解码，默认要求接口句柄为零。
- 地址/数据项配对：SendRRData 默认要求 Null Address + Unconnected Data；SendUnitData 默认接受 Connected Address(4) 或 Sequenced Address(8) + Connected Data。
- 只读语义：公开视图只保存 `const std::uint8_t` span，不复制载荷、不修改输入、不持有资源。

ENIP 封装头本身没有协议校验和字段，库不发明校验和；核验的完整性是长度、项边界、项数闭合和帧尾闭合。调用方仍应在 UDP/IP 或上层 CIP 安全层处理相应校验。

## 快速接入

```cpp
#include "enip/enip.hpp"

void handle_tcp(std::span<const std::uint8_t> bytes) {
    const auto summary = enip::validate_stream_fast(bytes);
    if (summary.status != enip::ParseStatus::ok) {
        disconnect_or_buffer(summary.error_offset, summary.status);
        return;
    }
}

void inspect_one_frame(std::span<const std::uint8_t> bytes) {
    const auto result = enip::parse_frame(bytes);
    if (!result.ok()) {
        return;
    }

    if (result.frame.has_send) {
        const auto& cpf = result.frame.send.cpf;
        use(cpf.address.type_id, cpf.data.data, cpf.data.length);
    }
}
```

## 公开 API

- `parse_frame(input, options)`：解析一个帧；输入不足时返回 `need_more_data`，适合 TCP 重组器。
- `parse_datagram(input, options)`：解析一个必须完整闭合的 UDP 数据报。
- `validate_stream(input, options)`：标准流核验，内部复用完整帧视图。
- `validate_stream_fast(input, options)`：低开销流核验，只物化错误和统计信息，适合网关热路径。
- `parse_cpf(input, view)`：完整 CPF 解析，保存前两个项的地址/数据视图。
- `open_cpf(input, reader)` 与 `CpfReader::next()`：逐项、有界地遍历 CPF。

`ParseOptions` 可以关闭 Send 命令检查、零接口句柄要求或地址/数据项类型配对；所有选项仍保留长度和 CPF 闭合检查。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

可用的安全验证选项：

```sh
cmake -S . -B build-asan -DENIP_ENABLE_SANITIZERS=ON -DENIP_BUILD_BENCHMARKS=OFF
cmake --build build-asan
ctest --test-dir build-asan --output-on-failure

cmake -S . -B build-tsan -DENIP_ENABLE_THREAD_SANITIZER=ON -DENIP_BUILD_BENCHMARKS=OFF
cmake --build build-tsan
ctest --test-dir build-tsan --output-on-failure
```

当前环境已通过 GCC 15 的 `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`、ASan/UBSan 和 TSan。容器中的 LeakSanitizer 受 ptrace 限制，CMake 测试在 ASan 构建中仅关闭 LSan，仍启用 AddressSanitizer 和 UndefinedBehaviorSanitizer。

## 性能

基准目标：

```sh
cmake --build build --target enip_benchmark -j
./build/enip_benchmark
```

本环境一次代表性结果（单核，GCC 15，`-O3 -DNDEBUG`）：

- 小 SendRRData 帧流：超过 1.55 GB/s，最近一次实测为 1568.76 MB/s。
- 最大 65511 字节载荷帧流：`max-frames-metadata` 只读取边界与 CPF 项，代表协议元数据核验吞吐。
- `max-frames-touched` 是额外串行触达每个载荷字节的保守内存归约，不代表解析器本身的协议核验吞吐。

库代码没有 `new`/`delete`、容器分配或锁；返回视图的有效期不得超过输入字节的生命周期。并发线程使用独立结果对象读取同一块不可变输入时没有共享可变状态。

## 集成方式

直接添加头文件目录并链接 CMake interface target：

```cmake
add_subdirectory(enip_validator)
target_link_libraries(your_target PRIVATE enip::validator)
```

也可以直接将 `include/enip/enip.hpp` 复制到现有工程，并以 C++20 编译。

安装后可使用包模式集成：

```cmake
find_package(enip_validator REQUIRED)
target_link_libraries(your_target PRIVATE enip::validator)
```
