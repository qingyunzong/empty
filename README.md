# Metric Downsample Store

一个 C++20、无第三方依赖、可直接静态链接到监控告警后端的持久化指标降采样存储库。它面向多线程高频写入、后台多粒度归档和原始段清理，使用追加 WAL、CRC 帧、不可变 rollup 文件和提交日志事务，保证强杀重启后不丢点、不重复累计。

## 能力与验收结果

- 多线程并发写入：写路径只做指标字典查表、原子序号、固定帧编码和一次 `pwrite`；后台归档不持有写锁。
- 多粒度查询：默认 `1s / 1m / 5m / 1h`，返回 `count、sum、min、max、last、last_timestamp`；也支持可由已存粒度整除的任意桶宽。
- 原子后台替换：rollup 临时文件先 `fsync` 再 rename，提交日志记录全部 rollup 与可删除原始段；提交后才发布查询视图并删除原始段。
- 强杀恢复：恢复时校验并截断撕裂尾帧、重放提交日志、加载 rollup CRC、删除未引用临时/孤儿文件、清理已提交原始段。
- 实测（本容器，Release，8 写线程，10,000,000 点，1ms 采样间隔，后台 25ms 归档）：
  - 写入 P99 约 `0.315 ms`，P999 约 `0.603 ms`，低于 `1 ms` 目标。
  - 最终数据约 `0.965 MiB`，等价原始帧约 `457.8 MiB`，空间缩减约 `99.79%`。
  - 重启和再次归档后计数/求和保持 `10,000,000` / `4,995,000,000`。
- 测试：CTest 包含功能/多粒度/并发、三个精确崩溃窗口 SIGKILL、三轮随机时刻 SIGKILL 压力，以及百万点 P99/压缩率性能测试。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

千万点规模基准（默认就是 10,000,000 点）：

```bash
./build/bench_metric_store --points 10000000 --threads 8
```

可选项：`--dir <path>`、`--segment-bytes <bytes>`、`--no-background`、`--no-sla`。测试和基准默认优先使用环境变量 `TMPDIR` 下的专属临时目录。

## 后端链接

CMake 方式：

```cmake
find_package(Threads REQUIRED)
target_link_libraries(your_alert_backend PRIVATE metric_downsample::metric_downsample)
```

也可以直接链接 `build/libmetric_downsample.a`，并包含 `include/`。

## 使用示例

```cpp
#include "metric_downsample/metric_store.hpp"

using namespace metric_downsample;

StoreConfig config;
config.data_dir = "/var/lib/monitor/metrics";
config.background_archive = true;
config.archive_interval = std::chrono::milliseconds(250);

auto store = MetricStore::open(config);

store->write("host.cpu.usage", 1700000040000000000LL, 42.5);

auto hourly = store->query(
    "host.cpu.usage",
    1699920000000000000LL,
    1700020000000000000LL,
    TimeGranularity::Hour);

store->archive_and_cleanup();  // 强制轮转并完成一轮归档/清理
```

`MetricStore` 的 `write`、`query`、`archive_and_cleanup` 可由不同线程调用；`close()` 应在业务线程停止使用存储后调用。

## 磁盘布局与一致性

```text
<data_dir>/
  raw/segment-<id>.raw          # 48 字节 CRC 原始帧，按段轮转
  rollup/<bucket_ns>/job-<job>  # 72 字节/条 CRC rollup 记录
  meta/metrics.log              # metric 名称到 uint64 ID 的追加字典
  meta/archive.log              # 归档事务提交记录（CRC 帧）
```

关键顺序：

1. 写线程追加原始帧；当前活动段不参与后台归档，满段后原子切换。
2. 归档任务只扫描未提交的封闭段，在内存中按所有粒度聚合，并校验每层计数等于源点数。
3. 每个粒度写临时 rollup、`fsync`、原子 rename、`fsync` 目录。
4. 向 `meta/archive.log` 追加事务：`job_id`、全部 rollup 相对路径/大小、源段 ID/点数/字节数，然后 `fsync`。
5. 提交成功后，在同一状态锁内发布新 rollup 并把源段标记为已归档；查询快照要么看到旧原始层且看不到新 rollup，要么看到新 rollup 且跳过已归档段。
6. 随后删除源段文件并从活动段表移除；已持有段对象的查询仍可通过未关闭的文件描述符读完。

若在第 3/4/5 步之间被 `SIGKILL`，重启后：

- 未提交的临时/孤儿 rollup 被删除，原始段保留并可重新归档；
- 已提交事务被重放，rollup 经 CRC 校验后加入查询层，源段被幂等删除；
- 撕裂的日志/原始尾帧按 CRC 和长度边界截断；
- 提交事务绑定完整源段集合，归档不会重复消费同一批原始段，查询也不会同时合并已提交原始段和对应 rollup。

## 内存与资源

- 写路径不做无界缓存；原始点直接进入段文件，查询按段/rollup 文件扫描或使用不可变 rollup 索引。
- 每个归档任务的聚合 map、记录向量和候选段快照在任务结束后释放；rollup 文件对象不可变，由共享指针管理。
- 所有文件描述符由 RAII 包装关闭，后台线程在 `close()` 时通过停止标志和条件变量 join。
- 已用 GCC 15 与 `-fsanitize=address,undefined` 运行功能、崩溃恢复、随机强杀和基准路径，未报告越界或未定义行为；当前执行环境的 ptrace 限制使 LeakSanitizer 无法初始化。
