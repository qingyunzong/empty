# skmap-engine

纯标准库 C++17 实现的 `sockmap` / `sockhash` 零拷贝套接字消息重定向与
Scatterlist 字节流引擎。它在用户态复刻 Linux 内核服务网格 / 边车加速数据
平面的核心语义：定长 `sockmap` 数组与四元组 `sockhash`、`SK_MSG` 裁决状态
机（`SK_PASS` / `SK_DROP` / `SK_REDIRECT`，含 `BPF_F_INGRESS`）、
`sk_msg` 环形散列表与 `msg_pull_data` / `msg_push_data` / `msg_pop_data`
切片、`msg_apply_bytes` / `msg_cork_bytes` 流语义、有界队列背压与 FIFO
续传、A→B→A 重定向环检测 / 异步解耦 / 调度深度限制，以及套接字关闭或
出错时从所有映射原子摘除并取消挂起重定向。

零外部依赖，仅需 C++17 编译器与 CMake ≥ 3.16。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

也可以直接运行测试可执行文件并按名称过滤：

```bash
./build/tests/skmap_tests            # 全部用例
./build/tests/skmap_tests cork        # 只跑名称含 cork 的用例
```

库目标为静态库 `skmap`（别名 `skmap::skmap`），公共头位于 `include/skmap/`，
umbrella 头为 `#include "skmap/skmap.hpp"`。库与测试均开启
`-Wall -Wextra -Wconversion -Werror`（GCC/Clang）。

## 目录结构

- `include/skmap/types.hpp`：裁决常量、`BPF_F_INGRESS`、`SocketState`
  （`TCP_CLOSE`）、`Tuple4`/`Tuple4Hash`、`Status`、C++17 `Span`。
- `include/skmap/scatterlist.hpp`：`Fragment`、`FragmentRing`、`SkMsg` 及
  `msg_pull_data` / `msg_push_data` / `msg_pop_data` /
  `msg_apply_bytes` / `msg_cork_bytes` 内联兼容函数。
- `include/skmap/sock_map.hpp`：`SockMap` 定长数组与 `SockHash` 四元组表。
- `include/skmap/socket.hpp`：`SkSocket` 生命周期、`BoundedByteQueue`
  有界 FIFO 队列 + 背压 pending、`StreamGate`（apply/cork 计数）。
- `include/skmap/policy.hpp`：`Verdict` / `VerdictContext` / `PolicyFn` 与
  `msg_redirect_map` / `msg_redirect_hash` 辅助裁决。
- `include/skmap/engine.hpp`：`SockmapEngine`（= `Engine`）门面、
  `RedirectChainGuard`、异步调度器、统计与线程安全。
- `src/`：对应实现；`tests/`：零依赖测试框架与 55 个自动化用例。

## 快速用法

```cpp
#include "skmap/skmap.hpp"
using namespace skmap;

SockmapEngine engine;
auto a = engine.create_socket(Tuple4{0x0A000001, 0x0A000002, 1000, 2000});
auto b = engine.create_socket(Tuple4{0x0A000003, 0x0A000004, 3000, 4000});
auto map = engine.create_sockmap(8);
map->set(0, b);

engine.set_policy([&](VerdictContext& ctx) {
    // 典型协议头改写：先线性化目标区间，再在头部插入 2 字节魔数。
    ctx.msg.pull_data(0, ctx.msg.size());
    auto hdr = ctx.msg.push_data(0, 2);
    hdr[0] = 'M'; hdr[1] = '1';
    // bpf_msg_redirect_map 等价物：查槽位并返回 SK_REDIRECT。
    return msg_redirect_map(ctx.msg, *map, 0, 0); // 默认投递到 b 的 tx 队列
    // return Verdict::redirect_ingress(b->id()); // BPF_F_INGRESS -> b 的 rx
});

engine.send(a->id(), ByteView(reinterpret_cast<const Byte*>("payload"), 7));
auto out = engine.drain_tx_all(b->id()); // "M1payload"
```

## 语义说明

- **映射与生命周期**：映射持有 `shared_ptr<SkSocket>`；`close_socket(id)` /
  `fail_socket(id)` 先安全冲刷 cork 残留，再在引擎锁内对所有已注册
  `SockMap`/`SockHash` 执行 `unbind_socket(id)`（每张表内部加锁、幂等），
  清空并取消目标为该套接字的 pending 重定向，最后置 `TCP_CLOSE`/`Error`
  并从注册表摘除。重复关闭返回 `false`，不会重复摘除或产生悬空句柄。
- **Scatterlist**：消息由环形 `FragmentRing` 中的共享页片段组成；
  `pull_data(start,end)` 对单片段区间直接返回片段内指针（零拷贝），跨片段
  区间才拷贝到内部连续视图并更新 `data()/data_end()`；`push_data` 在任意
  偏移插入零填充头并分裂/新增片段、更新总长；`pop_data` 原地裁剪并回收空
  片段，越界返回 `false`。
- **apply / cork**：策略在 `SkMsg` 上调用 `apply_bytes(n)` 后，引擎把最近
  裁决缓存为该流的免检裁决，后续 `send` 的前 `n` 字节（可跨多次写入、可在
  一次写入边界处精确拆分）不再触发策略并递减计数；`cork_bytes(n)` 使不足
  `n` 字节的写入进入半包缓冲，攒满后统一触发裁决；关闭时安全冲刷残留，
  超过 `SocketConfig::cork_max_bytes` 时强制冲刷并返回 `Status::Overflow`。
- **背压与保序**：每个套接字的 tx/rx 是有界字节水位 FIFO。目标队列放不下
  整条消息时，消息进入该目标的 pending FIFO（已有 pending 时新消息一律排队
  尾，绝不超车），`send` 返回 `Status::Again`；消费（`recv` / `drain_tx`）
  释放空间后按 FIFO 自动 `pump_pending` 续传，消息不拆分、不乱序、不丢字节。
- **防死锁**：所有跨套接字投递都经引擎的异步任务队列；`RedirectChainGuard`
  维护链路径与深度，检测 A→B→A 回边（`cycles_detected`）与超深链
  （`depth_limits`），被拦截的跳转为终态队列投递并结束链。
  `begin_hop_chain` + `run` 提供显式异步跳链驱动，互重定向场景必然终止。
- **线程安全**：`SockmapEngine` 的公共方法均由同一互斥量串行化；
  `SockMap`/`SockHash` 自带互斥量可独立使用；套接字句柄以 `shared_ptr`
  共享，配合 ASan/UBSan/TSan 构建可验证并发摘除与重定向压力。

## 测试覆盖

`tests/` 下的套件覆盖：跨多片段 `pull/push/pop` 字节级一致性与 400 步随机
模型对拍、`apply_bytes` 跨写入免检与缓存 DROP、`cork_bytes` 半包攒批 /
三次写入攒包 / 关闭冲刷 / 超限冲刷、tx/rx 队列满背压、FIFO 续传与 10 条
消息保序、映射多槽位 / 四元组 / 关闭全量摘除 / pending 取消、8+ 线程并发
摘除与重定向压力、A↔B 互重定向 / 自重定向 / 长链深度限制 / INGRESS 破环。
