# atomwal — 可嵌入的 C++20 原子 WriteBatch WAL 编解码与严格截断恢复内核

嵌入式事务存储引擎的多键复合写批（`WriteBatch`）在落盘时，整批载荷可能跨越多个
日志物理块。若中途某块发生**静默位翻转**或**掉电撕裂**，宽松的“读到多少放多少”
策略会把前一半键应用进状态机，破坏批次原子性。`atomwal` 提供一个零第三方依赖、
header-only 的 C++20 内核：

- 每条写批维护 **整体长度 `payload_len`、条目计数 `entry_count` 与双段校验和**
  （定长头段 `header_crc32c` + 变长载荷段 `payload_crc32c`，均为 CRC-32C）；
- 记录以字节流成帧，**天然跨越任意数量物理块**，不依赖扇区/块对齐；
- 重启恢复采用**严格五段校验扫描**：只有头校验、长度/越界、载荷 CRC、条目严格解码
  全部通过的整批才会重放；
- 遇到第一条损坏/撕裂记录即停止，并把日志**精确截断到该记录起始偏移**——也就是上一
  个完好写批的边界，`fsync` 截断后再重放；
- 经 **60,059 个崩溃注入用例（含逐字节撕裂前缀、全量单位翻转、块覆写、随机混沌）**
  与 **fork+SIGKILL 真实进程崩溃**验证，在普通构建与 **ASan+UBSan 消毒构建**下
  均为 **零半批泄露（ZERO_HALF_BATCH_LEAK）**。

## 目录结构

```
include/atomwal/
  result.hpp            WalError / Status（核心路径不抛异常）
  crc32c.hpp            CRC-32C（编译期表 + x86 SSE4.2 运行时分派，软件回退）
  batch.hpp             WriteBatch/Entry/Op 与严格条目编解码、LE 原语
  record.hpp            40 字节定长头 + 双段 CRC 的记录成帧/校验
  storage.hpp           ILogStorage、MemoryStorage、PosixFileStorage(pread/pwrite+fsync)
  sink.hpp              BatchSink 契约与带 undo 回滚的事务性 KvStore
  writer.hpp            WalWriter：整批一条记录原子追加 + 每批 fsync
  recovery.hpp          recover_log / recover_file：严格扫描、截断、先截断后重放
  fault_injection.hpp   位翻转/块覆写/撕裂前缀/CrashPointStorage 注入工具
  atomwal.hpp            umbrella 头文件
tests/                  mini_test 框架 + 5 个测试套件 + 无异常嵌入探针
examples/wal_demo.cpp   多块写批 + 撕裂恢复端到端演示
tools/verify.sh         一键：Release 构建/ctest + ASan/UBSan + 无异常探针
CMakeLists.txt          C++20 INTERFACE 库 atomwal + 测试/示例/安装规则
VERIFICATION.md         实际验证记录与数据
```

## 磁盘记录格式（v1，小端）

每条 `WriteBatch` 编码为一条连续记录，由两个独立校验和保护的段组成：

```
偏移  长度  字段
0     4     magic        u32 LE = 0x314C5741 ('A','W','L','1')
4     2     version      u16 LE = 1
6     2     header_len   u16 LE = 40
8     8     batch_id     u64 LE（WalWriter 单调分配，恢复后可续号）
16    8     payload_len  u64 LE（载荷段精确字节数 = 整体长度）
24    4     entry_count  u32 LE（条目计数）
28    4     flags        u32 LE（v1 必须为 0）
32    4     header_crc   u32 LE = CRC32C(头字节 [0,32))   —— 头段校验和
36    4     payload_crc  u32 LE = CRC32C(载荷段)          —— 载荷段校验和
40    …     payload 段：若干 Entry 拼接
```

单个 Entry 的载荷编码：

```
u8 op (1=Put, 2=Delete) | u32 key_len | u32 value_len | key[key_len] | value[value_len]
```

严格解码保证：长度字段不越界、无整数溢出、op 合法、Delete 的 value 必须为空、
恰好解析 `entry_count` 条且**载荷字节被精确消费（无尾随字节）**。

## 恢复内核的严格契约

`recover_log(storage, sink, options)` 从偏移 0 顺序扫描：

1. 读 40 字节头；不足 → `TruncatedRecord`（尾部撕裂头）。
2. 校验 magic/version/header_len/flags 与 `header_crc`；失败 → 头段不可信。
3. 校验 `payload_len` 不超过配置上限且不越过媒体末尾（溢出/撕裂防护）。
4. 读入整个载荷并校验 `payload_crc`。
5. 严格解码出恰好 `entry_count` 条 Entry。

任一阶段失败：扫描停在当前记录起始 `pos`（= 上一完好记录结尾边界），
置 `RecoveryReport::corruption_detected`；默认 `strict_truncate=true` 时调用
`storage.truncate(pos)` 并 `fsync`，把损坏记录及其后所有字节**精确移除**。
所有通过校验的整批先收集，**截断持久化之后**才按序调用 `BatchSink::apply_batch`；
因此恢复过程自身崩溃也不会让状态机看到半批。重放是 Put/Delete 赋值语义，天然幂等，
可安全重复恢复。

## 快速开始

```bash
# 普通构建 + 全部 ctest
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure

# 一键完整验证（Release -Werror、ASan+UBSan、-fno-exceptions -fno-rtti 探针）
tools/verify.sh

# 端到端演示（在当前目录生成 atomwal-demo.log）
./build/wal_demo
```

仅使用库时，把 `include/` 加入包含路径并 `#include <atomwal/atomwal.hpp>` 即可；
或在 CMake 中 `add_subdirectory(atomwal-repo)` 后链接 `atomwal::atomwal`
（header-only，无需链接额外库；POSIX 文件存储使用 libc 与 `<fcntl.h>/<unistd.h>`）。
`cmake --install build --prefix <prefix>` 会安装全部头文件与 `atomwalTargets.cmake`。

## 编程示例

```cpp
#include <atomwal/atomwal.hpp>
using namespace atomwal;

// 1) 写入：整批成帧、一次 append、每批 fsync
PosixFileStorage wal;
Status open = PosixFileStorage::open("engine.wal", wal, /*create=*/true);
if (!open.ok()) { /* 处理 IO 错误 */ }
WalWriter writer(wal, /*next_batch_id=*/1, /*sync_each_batch=*/true);

WriteBatch batch;
batch.put("order:1", "{...}");
batch.put("order:2", std::string(8192, 'x'));  // 大载荷跨多个物理块
batch.erase("order:3");
Status st = writer.append_batch(batch);

// 2) 重启恢复：要么整批重放，要么截断到上一完好边界
KvStore state;                 // 也可实现自己的 BatchSink
RecoveryReport report = recover_file("engine.wal", state);
if (!report.io_status.ok()) { /* 存储 IO 故障，可重试 */ }
if (report.corruption_detected) {
    // report.bad_record_offset == report.last_good_offset == 截断后的文件大小
    // 损坏/撕裂批及其后内容已被物理移除并 fsync
}

// 3) 在截断后的日志上继续写，批次号接续最后完好批次
PosixFileStorage reopened;
PosixFileStorage::open("engine.wal", reopened, /*create=*/false);
WalWriter next(reopened, report.last_batch_id + 1, true);
```

测试与崩溃注入可直接复用 `atomwal::fault::MemoryStorage`、`CrashPointStorage`
与 `fault::xor_byte / overwrite_block / torn_prefix`（见
`tests/test_crash_sweep.cpp`）。

## 验证结论（摘要，详见 VERIFICATION.md）

- 普通 Release（`-Wall -Wextra -Wpedantic -Wshadow -Werror`）：`ctest` 6/6 通过。
- ASan+UBSan Debug 消毒构建：`ctest` 6/6 通过，60,059 个注入用例与 1,169,827 项
  断言无任何内存/未定义行为报告。
- 崩溃扫描覆盖：日志每个字节的所有撕裂前缀长度（5,068）、每个字节的 8 种单位翻转
  （40,536）、40 个物理块采样点的全部 255 种单字节掩码（10,200）、6 种填充的
  整块覆写（240）、4,000 次随机混沌、CrashPoint 集成（15）。
- 真实 `fork()` 子进程在多块大批写入 5,000 字节后 `SIGKILL`：父进程恢复精确删除
  5,000 撕裂字节，回退到偏移 2,091（3 个完好批边界），状态与前缀 oracle 完全一致，
  二次恢复幂等干净。
- `-fno-exceptions -fno-rtti -Werror` 嵌入探针编译并运行通过。

## 设计边界

- 单写者 WAL 模型：恢复在新写者打开前完成；不支持多线程并发追加同一日志。
- 原子性来自成帧+严格校验+边界截断的结构保证；CRC-32C 可检测所有单位翻转与
  ≤32 bit 突发错误，双段 CRC 加严格结构解码构成纵深防御。
- `WalWriter` 默认每批 `fsync`；掉电耐久性还要求存储介质/文件系统尊重 `fsync`。
- 默认载荷上限 64 MiB（`WriteBatch::kDefaultMaxPayloadBytes` /
  `RecoveryOptions::max_payload_bytes`），可按嵌入式配置调整。
- 核心失败路径返回 `Status`/错误码而非抛异常，可在 `-fno-exceptions` 下编译；
  `KvStore` 的事务回滚在启用异常时捕获并 undo，禁用异常时直接应用。
