生产宿主机发生内核恐慌并经热重启恢复后，故障诊断守护进程必须从保留物理内存区读取 Linux `pstore`/`ramoops` 持久化环形缓冲以还原崩溃现场的 `dmesg` 与 `console` 日志；若未妥善处理环形区回绕指针与热重启引入的内存位翻转，关键崩溃栈便会永久丢失或乱码。请交付可嵌入宿主机崩溃采集服务的零第三方依赖 C++17 `ramoops` 解析与纠错恢复库。

库须在只读保留内存映像上实现三项核心机制：1）多区域布局与持久头校验：按配置尺寸将原始内存切分为若干 `dmesg`、`console` 与 `ftrace` 持久环形区，校验各区魔数头（`0x43474244`）、循环写指针 `start` 与有效字节数 `size` 的越界合法性，准确解卷跨越缓冲末尾回绕至起点的连续字节流；2）`(72, 64)` SECDED 扩展汉明码校验与纠正：对每 8 字节数据与 1 字节奇偶校验码计算 8 位校验子，精准定位并原地纠正任意单比特翻转（含校验位自身翻转），检测双比特不可纠正错误（DUE）并标记受影响块为损坏而不污染相邻好块；3）多崩溃分片重组：解析每条 `dmesg` 头部的崩溃序号、时间戳与分片编号，过滤空区与残留脏区，按时间与分片序重组完整可读的崩溃报告并统计单比特纠正与双比特报错计数。

构造含回绕日志、单比特位翻转及双比特损坏块的合成 `ramoops` 内存夹具完成验证。

## 交付物

零第三方依赖，仅使用 C++17 标准库。

- `include/ramoops/recovery.hpp`：公共 API，可直接嵌入崩溃采集服务。
- `src/recovery.cpp`：环形区解析、SECDED 编解码、崩溃分片重组实现。
- `tests/recovery_test.cpp`：合成内存夹具与穷举式单元测试（8800+ 断言）。
- `CMakeLists.txt`：静态库与 CTest 目标。

## 内存布局

每个持久环区在保留内存映像中按以下结构存放：

```
+---------------- persistent header (12 字节, 小端) ----------------+
| magic(4)=0x43474244 ("DBGC") | start(4) | size(4)                |
+---------------- data area (data_capacity 字节) -------------------+
| 环形字节流，逻辑字节 k 落在物理偏移 (start + k) % capacity       |
+---------------- ECC area (data_capacity / 8 字节) ----------------+
| 每 8 字节数据对应 1 字节 (72,64) SECDED 校验码                   |
+-------------------------------------------------------------------+
```

`data_capacity` 由配置的区总尺寸推导，保证为 8 的倍数；
`total_size = 12 + data_capacity + data_capacity/8`。
区之间通过 `ImageConfig` 描述偏移与类型（`dmesg`/`console`/`ftrace`），
`ImageConfig::makeLinear` 提供紧邻排布的便捷构造。

## 三项核心机制

### 1. 多区域布局与持久头校验

- 校验魔数 `0x43474244`；魔数不符判定为残留脏区（`dirty`），跳过且不影响相邻区。
- 校验 `start < data_capacity`、`size <= data_capacity` 及区几何是否落在映像内。
- `size == 0` 判定为空区（`empty`）。
- 按 `(start, size)` 将跨末尾回绕的环形流解卷为线性字节流，`start` 无需 8 字节对齐。

### 2. (72, 64) SECDED 扩展汉明码

每个码字含 64 个数据位、7 个汉明校验位与 1 个总体奇偶位（共 72 位）。
码字位置 1/2/4/8/16/32/64 为校验位，其余为数据位，位置 72 为总体奇偶位。

- 编码：数据位按其码字位置异或得到 7 位校验子；总体奇偶覆盖全部 71 个非总体位
  （64 数据位 + 7 校验位），这是能纠正“校验位自身翻转”的关键。
- 解码得到 7 位校验子与总体奇偶比较结果：
  - 校验子 0 且总体奇偶一致：无错。
  - 校验子非 0 且总体奇偶不一致：单比特错，校验子即翻转位的码字位置，原地纠正
    （数据位、汉明校验位均可纠正）。
  - 校验子非 0 且总体奇偶一致：偶数个比特错，判为双比特不可纠正错误（DUE）。
  - 校验子 0 且总体奇偶不一致：总体奇偶位自身翻转，可纠正。
- DUE 块只清零该 8 字节并记录物理块号，相邻好块不受污染；统计纠正数与 DUE 数。
- 仅对落在有效 `(start, size)` 区间内的块做 ECC，未触及块不影响计数。

### 3. 多崩溃分片重组

`dmesg` 区解卷后按 32 字节小端记录头 `DMGR` 分帧，字段为
魔数、崩溃序号 `crash_id`、纳秒时间戳、分片号、分片总数、载荷长度与保留字。

- 过滤空区、脏区及无法解析的尾部残留。
- 按 `crash_id` 分组，按时间戳排序崩溃、按分片号排序并去重分片，拼接为完整报告。
- 分片号连续且数量等于分片总数时标记 `complete`，否则标记为不完整。
- 记录头或载荷落入 DUE 块时分别置 `header_corrupt`/`body_corrupt`。

## 使用示例

```cpp
#include "ramoops/recovery.hpp"

ramoops::ImageConfig config = ramoops::ImageConfig::makeLinear({
    {ramoops::ZoneType::kDmesg,   dmesg_zone_size},
    {ramoops::ZoneType::kConsole, console_zone_size},
    {ramoops::ZoneType::kFtrace,  ftrace_zone_size},
});

// image 指向只读保留物理内存映像；recover 不修改它。
ramoops::RecoveryReport report =
    ramoops::RecoveryEngine(config).recover(image, image_size);

for (const auto& crash : report.crashes) {
    // crash.crash_id / timestamp_ns / reassembled_text / complete
}
// report.totals.single_bit_corrected / double_bit_errors
```

## 构建与测试

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

测试夹具覆盖：满环与非对齐 `start` 回绕、数据位/ECC 位单比特翻转、
同块双比特 DUE 与相邻块隔离、空区、残留脏区、越界 `start/size`、
区超出映像、只读映像不被修改，以及对 3 组数据模式穷举全部 72 个单比特翻转
和全部 2556 组双比特组合。
