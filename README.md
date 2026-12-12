# GPI：嵌入式 C++20 持久化图属性倒排索引库

GPI（Graph Property Index）是一个零第三方依赖、可静态链接的 C++20/POSIX 库，面向嵌入式图数据库的顶点属性更新、精确键值二级索引、顶点删除和崩溃恢复场景。

它解决的核心问题是：主属性表与倒排索引必须由同一条已提交操作流派生；多线程提交不能产生竞态；`SIGKILL`、进程消失或半写 WAL 后，重启必须丢弃撕裂尾部并恢复到完整批次，不能出现悬空顶点或索引命中已删属性。

## 能力

- 线程安全的 `Index`：`put`、`eraseProperty`、`eraseVertex`、`get`、`find`、`properties`、`vertices`、`indexEntries`。
- 支持 `Null`、`Bool`、`Int64`、`Double`、`String`、`Bytes`，数值使用固定宽度规范编码。
- `WriteBatch` 将多个 Put/删除合并为一个 WAL 帧和一次原子状态变更。
- 二级索引为 `(property_key, value) -> sorted vertex ids` 的精确倒排索引。
- WAL 使用 magic、版本、序号、长度、CRC32C 和帧边界；重启时校验并截断撕裂尾部。
- 快照只持久化主属性表，临时文件 + CRC + `rename` + 目录 `fsync` 原子发布；重启后重建倒排索引并重放快照之后的 WAL。
- 同一目录通过 `flock(2)` 防止多个进程同时打开；库内使用 `std::shared_mutex` 串行化提交临界区，读操作共享锁并返回拷贝/排序结果。
- 小基数属性和 posting 使用内联存储，减少高吞吐路径上的堆分配。

## 构建与测试

要求 C++20 编译器（已在 GCC 15.2 / Ubuntu 验证）和 CMake 3.20+。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure

# 运行示例
./build/gpi_basic_example "$TMPDIR/gpi-demo"

# 单核基准；mode 可为 all|existing|hot|mixed
taskset -c 0 ./build/gpi_bench 1000000 hot
```

一键执行构建、CTest 和基准：

```bash
./scripts/validate.sh
```

作为子目录嵌入已有 CMake 工程：

```cmake
add_subdirectory(third_party/gpi)
target_link_libraries(my_application PRIVATE gpi::gpi)
```

也可以 `cmake --install build --prefix /opt/gpi` 后链接 `libgpi.a` 并包含 `include/`。

需要针对本机 CPU 进一步优化基准时，可配置 `-DGPI_NATIVE_OPTIMIZATIONS=ON`。

## 快速使用

```cpp
#include "gpi/graph_property_index.hpp"

#include <memory>
#include <string>

using namespace gpi;

int main() {
    Config config;
    config.directory = "./gpi-data";

    std::unique_ptr<Index> db = Index::open(config);

    db->put(1, "name", Value("alice"));
    db->put(2, "name", std::string_view{"alice"});
    db->put(1, "age", Value(static_cast<std::int64_t>(31)));

    std::vector<VertexId> alice = db->find("name", Value("alice"));

    WriteBatch batch;
    batch.put(1, "city", "Shanghai");
    batch.eraseProperty(1, "age");
    batch.eraseVertex(2);
    db->commit(batch);

    db->checkpoint();
    db->close();
}
```

完整示例见 `examples/basic.cpp`。字符串字面量建议显式构造 `Value("...")`，或直接使用 `std::string_view` 便捷重载，以避免与 `Value` 的显式字符串构造产生重载歧义。

## 一致性与崩溃恢复

### 提交协议

1. 写线程获取 `std::shared_mutex` 的独占锁。
2. 将单个操作或整个 `WriteBatch` 编码为一条 WAL 帧：
   `magic | version | op | payload_length | sequence | payload | CRC32C`。
3. 通过循环 `write(2)` 写入完整帧；默认模式不逐条 `fsync`。
4. 在同一临界区内把该批次应用到主属性表和倒排索引：
   - 更新属性时先删除旧 `(key, old_value, vid)` posting，再写入新 posting；
   - 删除属性时同步移除对应 posting；
   - 删除顶点时遍历该顶点全部属性并清除所有索引 posting，然后删除主表记录。
5. 释放锁后，其他线程才能观察到该批次。

WAL 帧是提交边界。CRC 不匹配、长度越界或读到 EOF 时，恢复器会停在最后一个完整帧并 `ftruncate` 丢弃撕裂尾部。

### 快照与重放

- 快照文件包含主表所有顶点和属性，并带 CRC；倒排索引不单独落盘。
- 快照先写 `gpi.snapshot.tmp`，`fsync` 后 `rename` 为 `gpi.snapshot`，再 `fsync` 目录。
- 快照记录最后一个 WAL sequence。若检查点后崩溃在快照发布与 WAL 截断之间，重启会加载新快照并重放/跳过旧 WAL；sequence 过滤保证不会重复应用。
- 加载快照后先从主表重建二级索引，再按顺序重放快照之后的完整 WAL 批次。

因此，重启后的主表与索引始终是同一个已提交操作序列的确定性投影。

### 耐久级别

- 默认 `Config::fsync_on_commit = false`：每次提交仍调用 `write(2)`，数据进入内核页缓存。该模式保证进程被 `SIGKILL`、崩溃或容器重启后，已完整写入的帧可恢复；这正是题目中的强杀场景。
- 设置 `Config::fsync_on_commit = true`：每次提交后 `fsync(2)`，可进一步覆盖主机掉电场景，吞吐会明显受磁盘 fsync 延迟影响。
- `Config::fsync_on_checkpoint` 默认为 `true`，保证快照发布和 WAL 截断顺序。

### 已执行的验证

- `gpi_unit_tests`：基础 CRUD、类型、批量顺序、随机模型对照、频繁检查点、8 线程不相交更新、8 写线程 + 4 读线程混合压力、进程锁、WAL 撕裂和 CRC 损坏。
- `gpi_crash_test`：`fork` 工作进程执行混合 Put/Delete/Checkpoint，父进程在随机 15–160 ms 后发送 `SIGKILL`，连续 8 轮；每轮重启后扫描全部主属性和索引 posting，验证双向一致，然后继续写入并再次重启。
- CTest 结果：`2/2 tests passed`。
- 另用 ThreadSanitizer、AddressSanitizer + UndefinedBehaviorSanitizer 构建并运行上述测试，未发现数据竞争、内存错误或未定义行为。

## 单核性能

测试环境为容器内 Intel Core i7-1360P、GCC 15.2、Release `-O3`、单线程并通过 `taskset` 绑定单核；数据目录位于当前工作盘的 `TMPDIR`。默认模式为每条提交一次 `write(2)`，不做逐条 fsync；每次操作都包含 WAL 编码、CRC32C、WAL 追加、主表更新和倒排索引维护。

一次完整的 1,000,000 操作保守采样（`taskset -c 8 ./build/gpi_bench 1000000`）：

| 工作负载 | 吞吐 |
|---|---:|
| `put_hot_index_maintenance`：同一顶点/键，256 个循环值，强制旧索引桶删除和新桶建立 | 880,048 ops/s |
| `mixed_put_erase`：70% Put、15% 删除属性、15% 删除顶点 | 885,480 ops/s |

多轮采样中热点和混合模式通常处于约 0.8–1.4M ops/s；使用 `-march=native -flto` 的临时构建中，热点模式两轮分别约 1.085M 和 0.927M ops/s。共享主机的调度、睿频和后台负载会造成波动，因此基准应在目标部署环境中用 `scripts/validate.sh` 复测。

## 目录结构

```text
include/gpi/graph_property_index.hpp  公共 C++20 API
src/coding.hpp/cpp                    规范编码与 CRC32C（含 x86 SSE4.2 硬件路径）
src/wal.hpp/cpp                       WAL 帧、扫描、撕裂截断、目录锁
src/snapshot.hpp/cpp                  原子快照写入与校验加载
src/storage.hpp                       内联优化的顶点属性表和 posting list
src/graph_property_index.cpp          线程安全状态机与恢复装配
tests/                                 单元/模型/损坏测试与 SIGKILL 测试
bench/bench.cpp                        单线程吞吐基准
examples/basic.cpp                     嵌入式用法示例
scripts/validate.sh                    构建、CTest 和基准入口
```

## 适用边界

- 当前持久化实现面向 Linux/POSIX（`write`、`fsync`、`rename`、`flock`、目录 fsync）。
- 同一数据目录只允许一个 GPI 进程；同一进程内的多线程由库内部锁保护。
- 二级索引是精确键值索引，不提供范围扫描、全文检索或图遍历查询。
- 若需要跨进程多写者，应在 GPI 之上增加外部协调或共享存储锁协议。
