# 验证记录（2026-12-09，容器内 GCC 15.2.0 / CMake 4.2.3）

原始完整日志见 `docs/verification-run.log`（由 `LONG=1 bash scripts/verify.sh`
生成，包含 Release 与 ASan/UBSan 两套构建的 ctest 输出及 2×100k 随机回归）。

## 构建矩阵

| 配置 | 命令 | 结果 |
| --- | --- | --- |
| Release + 全警告 + `-Werror` | `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j` | 库/CLI/测试/示例全部零警告通过 |
| ASan + UBSan + `-fno-sanitize-recover=all` | `cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DBOXSTREAM_ASAN=ON` | 全部目标零警告通过 |
| 禁异常/禁 RTTI 嵌入配置 | `g++ -std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -Iinclude -c src/box_parser.cpp` | 编译通过；`examples/embed_example` 链接运行通过 |
| 安装产物外部消费 | `cmake --install build --prefix build/install` 后用独立 C++20 程序链接 `libboxstream.a` | 合法盒解析成功、嵌套回绕攻击返回 `IntegerOverflow@offset=8 depth=2` |

## 测试结果

- `boxstream_unit_tests`：**1929 checks, 0 failures**（Release 与 ASan 均跑过）。
  - 合法 `moov/trak/mdia/minf/stbl/stsd/dref/meta/ilst` 嵌套树几何与事件顺序。
  - 合法夹具全部切点（0..N）两段切分穷举 + 每字节一个 chunk + 固定块大小。
  - 攻击向量：`pos+largesize` 回绕（`UINT64_MAX-7`、`UINT64_MAX`）、
    `0x80000000`/`0xFFFFFFF0` 超长 u32、`size<8`、`largesize<16`、
    子箱越父界、截断头/截断扩展头/尾部残片、size=0 两种策略、
    深度 4 拒绝（`error.depth=5`）与 2000 层成功、箱数/字节配额、非法限额、
    观察者中止、空流、读取器失败不前进契约。
- `ctest` Release：**5/5 passed**；ASan/UBSan：**5/5 passed**
  （`boxstream_unit_tests`、`boxstream_random_malformed_regression`、
  `boxstream_reject_microbench`、`boxdump_fixture_smoke`、
  `boxstream_embed_example`）。
- 随机畸形嵌套回归（确定性种子，随机树/链、伪造长度、截断/翻转/插入/前缀变异、
  随机切块）：
  - ctest 内置：20,000 例 × 种子 `20261209`，ASan 下通过；
  - 追加：ASan 下 100,000 例种子 `20261209` → 528,668 项不变量检查，
    `invariant failures: 0`，无 sanitizer 报告；
  - 追加：ASan 下 100,000 例种子 `42` → 527,918 项检查，0 失败；
  - 拒绝码覆盖全部 8 类结构错误，完成率约 9–10%（其余均被分类拒绝）。
- 拒绝延迟微基准（Release `-O2`，每用例 20,000 轮）：
  - 最差用例平均 **229.3 ns（0.229 µs）**；多数攻击路径 62–230 ns；
  - 深度链拒绝平均 451 ns；断言阈值 5 µs，通过。

## 环境说明

当前沙箱中 LeakSanitizer 无法在 ptrace 包装下初始化
（`LeakSanitizer does not work under ptrace`），与库代码无关；
ASan/UBSan 的内存与未定义行为检查全程开启。CTest 对消毒构建统一注入
`ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:halt_on_error=1` 与
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`，因此直接
`ctest --test-dir build-asan` 即可复现全绿。
