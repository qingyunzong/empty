# LISP 转发控制库（C++17，零第三方依赖）

面向自研 Overlay 路由器的可嵌入 LISP（Locator/ID Separation Protocol，
RFC 9300 / RFC 9301 / RFC 9302，Map-Versioning 源自 RFC 6834）转发控制库。
纯 C++17 标准库实现，无任何第三方依赖，可作为静态库链接，也可直接把
`src/*.cpp` 与 `include/` 加入现有工程。

原始任务说明保存在 [`docs/task-spec.md`](docs/task-spec.md)。

## 能力清单

- **双栈 Radix Trie Map-Cache**：IPv4（32 位）/ IPv6（128 位）两棵二进制
  Radix Trie，最长前缀匹配；条目 TTL 过期（懒检查 + 主动清扫，过期深匹配
  会回退到更短的有效覆盖前缀）；负缓存动作码 `Natively-Forward` / `Drop` /
  `Send-Map-Request`；更细粒度映射覆盖粗粒度负缓存（LPM 共存语义）；
  Map-Reply 的 Authoritative 标志与 Map-Version 更新。
- **RLOC 选择器**：严格选取最小非 255 `Priority` 的活跃主集合；排除探活
  标记 Down 的 Locator；集合内按 `Weight` 用确定性流哈希做比例分流；全权重
  为 0 退化为等权；`Priority=255` 永不选用；主集合全灭自动降级到次优
  Priority 集合；同一 Flow 永远得到同一 RLOC。
- **8 字节数据面头部编解码**：`N/L/E/V/I` 标志（含 RFC 9300 的 `R/KK`
  低 3 位）、24 位 Nonce、32 位 Locator-Status-Bits（bit0 对应首个 RLOC）、
  12 位 Source / Dest Map-Version。
- **RFC 6834 模 2^12 版本比较**：严格按 RFC 有序步骤实现环形序号比较；
  版本 `0` 为 Null（未启用，不参与比较、不触发刷新）；正确处理 4095→1
  回绕（递增时跳过保留值 0）；检测到对端版本更新即入队 SMR
  （Solicit-Map-Request）刷新请求；并提供 ETR 侧“对端缓存过期”判定。
- **端到端门面** `lisp::LispForwarder`：`route()` 一次完成查缓存 → 负缓存
  动作 → RLOC 选择 → 头部构造；`observe_peer_version()` 接通版本检测与
  SMR 队列；`report_locator_probe()` 接通探活切换。

## 目录结构

```
include/lisp/
  ip_address.hpp      # IPv4/IPv6 地址与前缀：手写解析/格式化、包含判定、哈希
  time.hpp            # Clock / SystemClock / ManualClock（TTL 确定性测试）
  radix_trie.hpp      # 泛型二进制 Radix Trie<32|128, Value>，LPM/删除剪枝/遍历
  rloc_selector.hpp   # Locator/Flow、FNV-1a+SplitMix64 流哈希、RlocSelector
  version.hpp         # RFC 6834 环形比较、next_map_version、MapVersionMonitor/SMR
  lisp_header.hpp     # 8 字节 LISP 头编解码与 LSB 位助手
  map_cache.hpp       # CacheEntry/NegativeAction/MapCache/MapReplyUpdate
  forwarder.hpp       # LispForwarder 端到端门面与 RouteDecision
  lisp.hpp            # 统一包含入口
src/                  # 上述模块的实现（6 个 .cpp）
tests/                # 零依赖自测框架 + 5 个测试文件（36 个测试用例）
examples/basic_usage.cpp
CMakeLists.txt
```

## 构建与测试

需要 C++17 编译器（已在 g++ 15 / CMake 4.2 验证；亦可用 clang++）。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure     # 或直接运行 ./build/lisp_tests
./build/lisp_example                           # 端到端用法演示
```

不使用 CMake 时也可直接编译（库 + 测试）：

```bash
g++ -std=c++17 -O2 -Wall -Wextra -Iinclude -Itests \
    src/*.cpp tests/main.cpp tests/test_*.cpp -o lisp_tests
./lisp_tests
```

测试结果：97,999 项断言全部通过，0 失败；Release 下 `-Wall -Wextra
-Wpedantic -Wshadow -Wconversion` 零警告；ASan+UBSan 运行无报告。

## 快速使用

```cpp
#include "lisp/lisp.hpp"
using namespace lisp;

LispForwarder router;

// 1) 粗粒度负缓存：未知 /8 前缀直接 Drop，抑制泛洪
router.cache().insert_negative(
    *IpPrefix::parse("10.0.0.0/8"), NegativeAction::Drop,
    std::chrono::minutes(10), /*authoritative=*/true);

// 2) 更细粒度正向映射覆盖粗粒度负缓存（LPM 生效）
router.cache().insert_mapping(
    *IpPrefix::parse("10.1.2.0/24"),
    {Locator{*IpAddress::parse("192.0.2.10"), /*prio=*/1, /*weight=*/3, true},
     Locator{*IpAddress::parse("198.51.100.20"), 1, 1, true}},
    std::chrono::minutes(5), /*map_version=*/4090, /*authoritative=*/true);

Flow flow;
flow.src = *IpAddress::parse("192.168.1.10");
flow.dst = *IpAddress::parse("10.1.2.34");
flow.src_port = 51000; flow.dst_port = 80; flow.protocol = 6;

RouteDecision d = router.route(*IpAddress::parse("10.1.2.34"), flow);
if (d.should_forward()) {
    LispHeader h = router.build_header(d);   // V=1, Dest MV=4090, LSB 反映探活
    auto wire = h.bytes();                  // 恰好 8 字节，网络序
    // 把 wire 追加到 UDP 4341 封装之后，发往 d.locator->rloc
}

// 3) 探活失效：主集合全 Down 后自动降级到 Priority 2
router.report_locator_probe(*IpPrefix::parse("10.1.2.0/24"),
                            *IpAddress::parse("192.0.2.10"), false);

// 4) 对端版本回绕更新（4090 -> 5）触发 SMR 刷新
router.observe_peer_version(*IpPrefix::parse("10.1.2.0/24"), /*peer=*/5);
for (const SmrRequest& req : router.take_pending_smr()) {
    // 针对 req.prefix 发送 LISP Map-Request
}
```

TTL 测试与确定性模拟使用 `ManualClock`：

```cpp
auto clock = std::make_shared<ManualClock>();
LispForwarder router(clock);
router.cache().insert_mapping(prefix, locs, std::chrono::milliseconds(500));
clock->advance(std::chrono::milliseconds(600));   // 条目过期
```

## 头部线格式说明

库按 RFC 9300 的 8 字节 LISP 头实现，并遵循 RFC 9302（替代 RFC 6834）的
Map-Version 编码。第 2 个 32 位字是 RFC 定义的 `Nonce/Map-Version` 重载字段：

- `V=0`：低 24 位为 Nonce（`N=1` 时有效）；
- `V=1`：高 12 位为 Source Map-Version，低 12 位为 Dest Map-Version；

第 3 个 32 位字为 Instance ID / Locator-Status-Bits；本库的 8 字节编解码以
`I=0` 的 32 位 LSB 语义为主，`I` 标志原样保留。所有多字节字段按网络序
（大端）序列化，超宽值自动掩码。字节级断言见
`tests/test_lisp_header.cpp`（例如版本头 `src=0xABC,dst=5,lsb=3` 编码为
`50 AB C0 05 00 00 00 03`）。

## 版本比较语义

`map_version_is_newer(candidate, base)` 是 RFC 6834 第 N=12 位有序步骤的
直接翻译：

- 相等 → 同版本；
- 数值上 `candidate > base` 且差值 `<= 2048` → candidate 更新；
- 数值上 `base > candidate` 且差值 `> 2048` → candidate 更新（跨回绕）；
- 否则 candidate 更旧。

RFC 示例（base=69）：`2117`（距离 2048，含边界）为新，`2118`（距离
2049）为旧；回绕场景 `4090 → 5`（环形前向距离 11）判定为新并触发 SMR。
边界对半环的归属严格按 RFC 步骤中的 `<=` / `>` 区分，测试中显式固化了该
行为。`next_map_version(4095)==1`（跳过 Null 0）。

## 需求与测试追溯

| 需求 | 关键测试 |
| --- | --- |
| 负缓存命中动作 | `test_negative_cache_actions`、`test_negative_cache_hit_actions_end_to_end` |
| 双栈 Radix Trie / TTL / 细粒度覆盖 / 权威标志 | `test_map_cache.cpp` 全部用例、`test_ipv6_forwarding_path` |
| 主备 Priority 故障降级 | `test_primary_set_failover_degradation`、`test_primary_backup_priority_failover_end_to_end` |
| 权重分流精度 | `test_weighted_distribution_precision`（1:3 实测 0.2492）、`test_weighted_sharing_precision_through_forwarder`（0.2487）、`test_all_zero_weights_degrade_to_equal` |
| 确定性哈希与 255 排除 | `test_deterministic_flow_hash`、`test_priority_and_255_never_used`、`test_exact_weighted_buckets` |
| 8 字节头部编解码 | `tests/test_lisp_header.cpp` 全部用例（精确字节、往返、掩码、LSB 序数） |
| 12 位回绕触发刷新 | `test_rfc6834_worked_example`、`test_wrap_across_4095`、`test_monitor_triggers_smr_on_wrapped_peer_update`、`test_map_version_wrap_header_triggers_smr` |

## 设计说明

- 库本身非线程安全（典型路由器单事件循环使用）；多线程嵌入时由调用方在外层
  加锁，或为每个工作线程持有独立实例。
- 指针/引用（`RouteDecision::entry`、`Locator*`）指向 Map-Cache 内部节点，
  仅在本次路由决策后、缓存发生变更前使用。
- 时间源通过 `lisp::Clock` 注入；默认使用 `std::chrono::steady_clock`。
- 不使用任何网络套接字或平台头文件，IP 解析/格式化均为手写，便于交叉编译
  与嵌入式移植。
