# RingLog — 单调纪元环形分段日志内核

RingLog 是一个可嵌入的 C++20 本地日志存储库，针对预分配环形分段文件复用、文件边界切换和落盘瞬间掉电场景提供：

- 显式小端、CRC32C 保护的 128 字节单调纪元帧头；
- 512 字节扇区对齐的帧、双副本段描述符和尾部零边界护栏；
- 掉电撕裂后的扇区级重同步恢复内核；
- 原子预留偏移、序号、引用计数和段状态机，前台追加快路径无互斥锁；
- 后台段回收与前台追加通过 CAS/引用计数协调，不持有业务锁；
- ThreadSanitizer 并发测试、随机半扇区撕裂断电模拟器和真实 POSIX 文件后端测试。

## 解决的核心问题

环形段被复用时，旧纪元的数据扇区仍可能保留在磁盘上，并且其帧校验和依然合法。若恢复扫描只按“魔数 + CRC”寻找尾块，就可能把上一轮历史记录当成当前新写入，造成序列号/状态回退。

RingLog 为每次段复用分配单调递增的 `epoch`（段代际）。每个数据帧同时在帧头和段描述符中携带该纪元；恢复时只接受与当前有效段描述符纪元一致的帧。旧纪元帧即使 CRC 完整也会被过滤，因此不会复活。

## 磁盘布局

每个分段文件大小为 `segment_capacity`，按 512 字节扇区布局：

| 偏移 | 内容 |
|---:|---|
| `0` | 段描述符副本 A，一个扇区，含 `descriptor_sequence`、`epoch`、容量、数据边界和 CRC32C |
| `512` | 段描述符副本 B，相同新代际；更新时先写高序号副本，掉电后选择有效且序号最高的描述符 |
| `1024` 起 | 扇区对齐数据帧，顺序原子预留；撕裂后按扇区边界重同步 |
| `capacity - 512` | `BoundaryGuard` 零填充边界扇区，记录当前纪元、边界令牌和 active 标记 |

数据帧布局：

- `[0, 128)`：显式序列化帧头（magic、version、flags、epoch、sequence、segment id、segment epoch、payload length、payload CRC、header CRC、total size、frame type）；
- `[128, 128 + payload_length)`：载荷；
- 剩余空间以零填充到 `512` 的整数倍。

帧大小始终是扇区整数倍，帧起点始终 512 对齐。所有多字节整数使用显式小端编码，不依赖结构体填充或本机字节序。

## 恢复协议

1. 读取两个段描述符扇区，校验 magic、版本、布局和 CRC32C；选择 `descriptor_sequence`/`epoch` 最高的有效副本。
2. 从数据区起点按扇区扫描候选帧头；帧头 CRC、布局、载荷 CRC、段 ID 和纪元必须全部匹配。
3. 遇到撕裂帧时，不把整个段判死，也不跨越到任意历史帧；每次前进一个扇区继续寻找同一当前纪元的完整帧，以支持并发预留导致的低位空洞和高位已提交帧。
4. 校验尾部 `BoundaryGuard`，用其中单调递增的 boundary token 选择最近的活动段；标记损坏时回退到最大序列号/最高水位推断。
5. 全局序列号取所有恢复帧最大序列号加一，避免重启后重用序号。
6. 对成功返回的 `append()`，库已完成整帧写入和 `fdatasync`（或自定义存储的 `sync()`）；模拟验证以“调用成功且未注入异常”为已提交账本。

## 并发与回收

- `append()` 使用 `atomic<uint64_t>` + CAS 预留连续扇区范围，并使用全局原子序列号。
- 每个段有原子状态：`Ready / Active / Draining / Sealed / Reclaiming`。
- 追加线程在写帧前增加段引用；回收者把段 CAS 到 `Reclaiming` 后等待引用归零，再写新纪元描述符和护栏。
- 回收异常会把状态回滚到 `Sealed`，避免故障注入或 I/O 错误后永久卡在 `Reclaiming`。
- 后台线程周期性调用 `reclaim_available()`；支持 `Ring` 策略和基于 `reclaim_watermark` 的 `Checkpoint` 策略。
- `IStorage` 是可嵌入后端接口；仓库提供 `PosixStorage`、线程安全的 `MemoryStorage` 和故障注入 `FaultStorage`。

## 构建与测试

要求 CMake >= 3.20、支持 C++20 的编译器和线程库。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure

# 2000 轮随机半扇区/随机字节/扇区边界撕裂模拟
./build/tests/ringlog_crash_sim --rounds 2000 --seed 20261209

# 真实 pwrite/fdatasync 文件后端
./build/tests/ringlog_crash_sim --backend file --rounds 100 --seed 13579

# ThreadSanitizer 构建与全部测试
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DRINGLOG_ENABLE_TSAN=ON
cmake --build build-tsan -j"$(nproc)"
RINGLOG_TEST_DIR="$TMPDIR/ringlog-tsan" TSAN_OPTIONS=halt_on_error=1 \
  ctest --test-dir build-tsan --output-on-failure
```

一键执行普通构建、CTest、2000 轮内存撕裂、100 轮文件撕裂和 TSan：

```bash
./scripts/verify.sh
```

测试程序退出码为 0 表示所有断言通过；故障模拟器会输出每类撕裂数量、已验证的当前纪元已提交记录数和被检查的旧纪元记录数。

## 嵌入式用法

```cpp
#include "ringlog/ringlog.hpp"

ringlog::Config config;
config.directory = "./ringlog-data";
config.segment_count = 8;
config.segment_capacity = 64ULL * 1024 * 1024;
config.max_payload = 64 * 1024;
config.reclaim_mode = ringlog::Config::ReclaimMode::Ring;
config.start_reclaimer = true;

ringlog::RingLog log(config);

std::vector<std::uint8_t> payload = {1, 2, 3, 4};
ringlog::AppendResult result = log.append(payload);

ringlog::RecoveryResult recovery =
    ringlog::RingLog::scan(config, ringlog::make_posix_storage_factory(config.directory));
for (const ringlog::Record& record : recovery.records) {
    // record.sequence / record.epoch / record.payload
}
```

使用自定义块设备或内存盘时，向 `RingLog` 构造函数传入 `ringlog::StorageFactory` 即可，无需依赖 POSIX 文件系统。

## 目录

- `include/ringlog/`：公开 API、帧/描述符格式、存储接口和 POSIX/内存后端。
- `src/format.cpp`：CRC32C、帧头与段描述符编解码。
- `src/ringlog.cpp`：恢复扫描、原子追加、段状态机和后台回收。
- `tests/test_ringlog.cpp`：格式、撕裂、旧纪元过滤、真实文件并发回收测试。
- `tests/crash_sim.cpp`：多轮随机断电/半扇区撕裂模拟器。
- `tests/fault_support.hpp`：崩溃控制器和故障存储。
- `scripts/verify.sh`：完整验证入口。
