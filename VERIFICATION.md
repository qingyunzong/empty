# 验证报告：atomwal 原子 WriteBatch WAL 与严格截断恢复内核

日期：2026-12-09（Asia/Shanghai）

## 环境

- 编译器：`g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0`，C++20（`-std=c++20`，`CMAKE_CXX_EXTENSIONS=OFF`）
- CMake：`cmake version 4.2.3`
- 平台：Linux x86_64，16 核；沙箱内 `/tmp` 不可用，临时文件统一使用 `$TMPDIR`
- 未安装 clang；消毒编译使用 GCC 的 `libasan`/`libubsan`
- 说明：该沙箱以 ptrace 类机制运行，LeakSanitizer 无法工作
  （`LeakSanitizer does not work under ptrace`），因此消毒运行设置
  `ASAN_OPTIONS=detect_leaks=0`；ASan 内存越界/use-after-free 等与 UBSan
  未定义行为检查全部启用并以 `halt_on_error=1` 中止。

## 一键复现

```bash
tools/verify.sh
```

该脚本依次执行：

1. Release 配置 + 构建，警告选项 `-Wall -Wextra -Wpedantic -Wshadow -Werror`；
2. `ctest --test-dir build --output-on-failure`；
3. 配置 `build-san`（`-DATOMWAL_SANITIZE=ON`，即
   `-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all`），
   构建并在 `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1`、
   `UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1` 下运行 ctest；
4. 用 `-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Werror`
   编译并运行 `tests/embed_probe.cpp`。

本次运行结果：`VERIFY_EXIT=0`，末尾输出 `ALL VERIFICATION STAGES PASSED`。

## ctest 结果

普通 Release 构建（`build/`）：

```
1/6 Test #1: test_codec       Passed    0.00 sec
2/6 Test #2: test_format      Passed    0.02 sec
3/6 Test #3: test_recovery    Passed    0.07 sec
4/6 Test #4: test_crash_sweep Passed   0.45 sec
5/6 Test #5: test_real_crash  Passed    0.02 sec
6/6 Test #6: wal_demo         Passed    0.02 sec
100% tests passed, 0 tests failed out of 6
```

ASan+UBSan 消毒构建（`build-san/`）：

```
1/6 Test #1: test_codec       Passed    0.01 sec
2/6 Test #2: test_format      Passed    0.28 sec
3/6 Test #3: test_recovery    Passed    0.08 sec
4/6 Test #4: test_crash_sweep Passed   43.85 sec
5/6 Test #5: test_real_crash  Passed    0.04 sec
6/6 Test #6: wal_demo         Passed    0.04 sec
100% tests passed, 0 tests failed out of 6
```

消毒构建全过程无任何 ASan/UBSan 诊断输出；`test_crash_sweep` 直接在消毒环境
复跑同样输出 `CRASH_INJECTION_RESULT: 60059 injection cases, ZERO_HALF_BATCH_LEAK`
与 `[test_crash_sweep] PASSED (1169827 checks)`，退出码 0。

默认选项的全新构建（`cmake -S . -B build-default`，不带 `WERROR/SANITIZE`）
与额外严格警告构建（`-DCMAKE_CXX_FLAGS="-Wold-style-cast -Wconversion
-Wsign-conversion"` 且 `ATOMWAL_WERROR=ON`）均编译零警告、ctest 6/6 通过。

## 各套件覆盖与断言规模

| 套件 | 检查数 | 覆盖内容 |
| --- | ---: | --- |
| `test_codec` | 696 | 条目编解码往返；空批；每个截断前缀；未知 op；Delete 带值；计数不符/尾随字节；长度溢出；CRC32C 已知向量 `crc32c("123456789")==0xE3069283` |
| `test_format` | 20,159 | 40 字节头布局与双 CRC 字段；头 40 字节逐位翻转检测；载荷每个字节单位翻转的 CRC 检测；magic/version/header_len/flags 伪造（含重算 CRC）；跨块双记录 |
| `test_recovery` | 99 | 内存/文件 happy path 与前缀 oracle 状态比对；文件重开+续号写入；截断后二次恢复幂等；Sink 失败不截断；伪造计数记录严格拒绝并归零截断；真实文件字节翻转后精确截断到记录边界 |
| `test_crash_sweep` | 1,169,827 | 60,059 个注入用例（见下） |
| `test_real_crash` | 25 | `fork()` 子进程分块写大批后 `SIGKILL`，父进程恢复 |
| `wal_demo` | 端到端 | 4 个跨 4KiB 块大批（176,892 字节日志）；外部撕裂 12,000 字节后恢复 |
| `embed_probe` | 运行通过 | `-fno-exceptions -fno-rtti -Werror` 下完整写/撕/恢复路径 |

## 崩溃注入扫描的用例构成（`test_crash_sweep`）

固定夹具：6 个多键批，日志镜像 5,067 字节，逻辑物理块 128 字节共 40 块；
每条记录的 `[start,end)` 偏移由成帧尺寸预先计算。每个用例都执行：

- 运行真实 `recover_log`（`MemoryStorage` + `RecordingSink` + `KvStore`）；
- 断言重放批数恰为应有的前缀长度 `k`，批 id 为 `1..k`、条目数与夹具一致；
- 断言 `KvStore` 快照与“把前 `k` 个原始批直接应用到参考 `KvStore`”的 oracle 完全相等；
- 断言恢复后媒体大小、`report.last_good_offset`、`report.bad_record_offset`
  都等于同一上一完好边界；损坏用例还断言 `truncated_bytes` 精确。

| 注入类别 | 用例数 | 期望/实测结果 |
| --- | ---: | --- |
| 逐字节撕裂前缀 `p=0..5067` | 5,068 | 每个 `p` 都只重放完整记录前缀；`p` 恰为边界时 clean EOF，否则截断到该记录起点 |
| 全日志每个字节 × 8 种单位翻转 | 40,536 | 任意单位翻转都被头/载荷 CRC 或结构校验拒绝在所属记录，精确回退到 `starts[record]` |
| 40 个块采样字节 × 255 种非零掩码 | 10,200 | 单字节任意损坏（≤8 bit 突发）全部检出并精确回退 |
| 40 块 × 6 种填充（0x00/0xFF/0xAA/0x55/0x13/0xEC）整块覆写 | 240 | 首损坏字节所属记录被拒，回退到其起点 |
| 确定性 xorshift 随机混沌（单位翻转/随机撕裂/随机块覆写） | 4,000 | 始终满足前缀+oracle+边界不变量 |
| `CrashPointStorage` 驱动真实 `WalWriter` 的崩溃点集成 | 15 | 注入 `CrashInjected` 后恢复契约成立；崩溃点恰在边界（0 字节撕裂）时为干净 EOF |
| **合计** | **60,059** | **`CRASH_INJECTION_RESULT: 60059 injection cases, ZERO_HALF_BATCH_LEAK`** |

该扫描在普通构建约 0.4–0.8 秒完成；在 ASan+UBSan 下整个 ctest 套件约 44–50 秒。

## 真实进程崩溃（`test_real_crash`）摘录

子进程用 `PosixFileStorage` + 512 字节分块的 `ChunkedCrashStorage`：
先写 3 个每批约 697 字节并 `fsync` 的完好批（累计 2,091 字节），再写
24 条 × 1200 字节值、记录总长 25,696 字节的大批；在该记录写入 5,000 字节
（非块对齐撕裂）后 `kill(getpid(), SIGKILL)`。父进程 `waitpid` 确认
`WIFSIGNALED && WTERMSIG==SIGKILL`，随后：

```
crash harness: SIGKILL after 5000 bytes of in-flight record
post-crash WAL size: 7091 bytes (torn big batch included)
strict truncation removed 5000 torn/corrupt bytes; boundary=2091
REAL_CRASH_RESULT: fork+SIGKILL mid multi-block write recovered to the last
intact boundary with ZERO_HALF_BATCH_LEAK
[test_real_crash] PASSED (25 checks)
```

即：文件 7,091 = 2,091（3 个完好批）+ 5,000（撕裂大批前缀）；恢复因
声明载荷超出可用字节判定 `TruncatedRecord`，精确截断 5,000 字节到偏移 2,091，
仅重放前 3 批，状态与 oracle 一致；对截断后文件再次恢复得到 clean EOF 且
状态相同（幂等）。消毒构建下该测试同样通过。

## 端到端演示（`wal_demo`）摘录

```
[write] 4 atomic batches appended, log size=176892 bytes
[recover] clean replay: 4 batches, 52 entries, 44 keys
[crash] simulated power-loss tear: 176892 -> 164892 bytes
[recover] strict rollback: corruption=record truncated at log tail at offset=132669,
          truncated=32223 bytes, replayed=3 batches, keys=33
WAL_DEMO_OK: atomic batch semantics and strict truncation verified
```

恢复后断言 `account:4:*`（被回退批）不存在、`account:3:0` 存在、
`account:3:11` 的 Delete 已生效，进程退出码 0（ctest 中作为 `wal_demo` 注册）。

## 嵌入与安装验证

- `cmake --install build --prefix "$TMPDIR/atomwal-install"` 成功安装
  9 个头文件到 `include/atomwal/` 与 `lib/cmake/atomwal/atomwalTargets.cmake`。
- `tests/embed_probe.cpp` 以 `-fno-exceptions -fno-rtti -Werror` 编译运行：
  `EMBED_PROBE_OK (crc32c='9d58624d', records=1, keys=2)`。
- 库为 header-only `INTERFACE` 目标 `atomwal::atomwal`，C++20；核心失败路径
  返回 `Status`/`WalError`，不依赖异常或 RTTI，无第三方依赖。

## 结论

需求中的三项硬性验证均已在本环境实际执行通过：崩溃注入（60,059 用例 + 真实
SIGKILL）证明任意撕裂/位翻转下恢复只重放完整前缀并精确截断到上一完好批边界；
ASan+UBSan 消毒编译与运行无告警；无异常/无 RTTI 嵌入编译通过。零半批泄露。
