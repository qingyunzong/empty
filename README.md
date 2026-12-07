透明多链路互联协议 TRILL（RFC 6325）在二层以太网之上以 16 位 RBridge 昵称（Nickname）替代传统生成树实现全网等价多路径转发（ECMP），并由多棵预计算的多播分发树（Distribution Tree）承载广播、未知单播与组播（BUM）帧。为杜绝二层环路与多余泛洪，每台 RBridge 必须严格执行昵称冲突裁决、基于入向接口与树根昵称的逆向路径转发（RPF）校验以及按 VLAN/组播组的分发树剪枝，同时在共享链路仅允许指定转发器（Appointed Forwarder, AF）收发本地终端帧。为数据中心二层路由桥接设备实现一套可嵌入、零外部依赖的 C++17 TRILL 转发与控制库。核心功能：1）TRILL 6 字节封装头编解码（Version、Reserved、M 多播位、Op-Length、6 位 Hop Count、Egress/Ingress Nickname），落实 Hop Count 递减至 0 丢弃与非法保留昵称（`0x0000`/`0xFFC0..0xFFFF`）拦截；2）RBridge 昵称分配与冲突裁决器：比较 Nickname Priority（高者胜出）与 6 字节 System ID（大者胜出），败者自动放弃冲突昵称并从可用池重新选择确定性空闲昵称；3）多播分发树 RPF 校验与 VLAN 剪枝引擎：维护每棵分发树的树根昵称、合法上游邻接集合与下游出接口 VLAN 兴趣位图，收到 M=1 帧时若入接口不在该树针对 Ingress RBridge 的合法 RPF 邻接中则立即丢弃，仅向订阅对应 Inner VLAN 的下游分支复制转发，并结合每 VLAN 的 Appointed Forwarder 标志过滤非 AF 端口的本地帧注入。通过昵称冲突重选、RPF 非法入接口丢弃、VLAN 分支剪枝及 AF 切换防环测试验证。

## 实现概览

零外部依赖的 C++17 静态库 `trill`，仅使用标准库，可直接嵌入数据中心 RBridge 数据/控制面。

- `include/trill/common.hpp`：昵称、VLAN、System ID 基础类型与保留昵称（`0x0000`、`0xFFC0..0xFFFF`）判定。
- `include/trill/header.hpp` / `src/header.cpp`：6 字节 TRILL 头编解码与 Hop Count 递减。
- `include/trill/nickname_allocator.hpp` / `src/nickname_allocator.cpp`：昵称分配与冲突裁决器。
- `include/trill/distribution_tree.hpp` / `src/distribution_tree.cpp`：分发树 RPF 校验、VLAN 兴趣位图剪枝与 AF 过滤引擎。
- `include/trill/rbridge.hpp` / `src/rbridge.cpp`：单机 RBridge 集成门面，串联解封装、Hop 递减、RPF/剪枝/AF 与本地封装。
- `tests/test_trill.cpp`：无第三方依赖的断言式测试套件。

## TRILL 头格式（RFC 6325 §2.2）

```
字节 0: Version(2b) | Reserved(1b) | M(1b) | Op-Length(4b)
字节 1: Hop Count(6b)
字节 2-3: Egress Nickname（多播时为分发树树根昵称）
字节 4-5: Ingress Nickname
```

编码/解码均强制：Version=0、Hop Count∈[1,63]、Egress/Ingress 均非保留昵称。
`decrementHopCount` 在每跳转发前就地递减，结果为 0 时返回 `kHopCountZero`，调用方必须丢帧。

## 昵称冲突裁决

`NicknameAllocator` 按申请昵称分组，组内依次比较 Nickname Priority（高者胜）与 6 字节 System ID（大者胜）。裁决分两遍完成：先确定所有分组胜者并占用其昵称，再让所有败者（System ID 排序保证确定性）依次取可用池中最小空闲昵称，池耗尽返回 `kPoolExhausted`。同一 System ID 重复提交会覆盖旧申请。

## 多播 RPF、剪枝与 AF

`DistributionTreeEngine` 为每棵树维护：

- 树根昵称与“Ingress 昵称 → 唯一合法入端口”的 RPF 邻接表，入端口不匹配立即返回 `kRpfFailed` 丢帧；
- 每个下游出端口的 4094 位 VLAN 兴趣位图（`std::bitset`），仅向订阅 Inner VLAN 的分支复制；
- 每端口每 VLAN 的 Appointed Forwarder 位图：非 AF 端口既不能注入本地终端帧（`allowLocalIngress`），也不会收到 BUM 解封装副本，AF 切换天然避免共享链路双注入成环。

## 构建与测试

```
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

测试覆盖：保留昵称拦截、Hop Count 归零丢弃、优先级/System ID 冲突重选、多冲突组确定性重排与池耗尽、RPF 非法入接口丢弃、VLAN 分支剪枝、AF 切换防环，以及 `RBridge` 端到端转发。
