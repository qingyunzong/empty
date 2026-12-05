企业级消息中间件（RabbitMQ 架构）在 AMQP 0-9-1 协议上提供灵活的 Exchange-Binding-Queue 拓扑、多通道帧复用以及带死信（Dead-Letter Exchange, DLX）与每消息/每队列 TTL 的复杂重试链。请为消息代理内核实现一套可嵌入的 C++17 AMQP 0-9-1 帧解析、拓扑路由与死信生命周期库（零第三方依赖，`-Wall -Wextra -Wconversion -Werror`）。实现要点：1）严格按大端二进制格式编解码 AMQP 0-9-1 帧（`Method`、`Content Header`、`Content Body`、`Heartbeat` 及尾字节 `0xCE` 帧结束符校验），支持多 Channel 交错到达的流式分片重组与 `Basic.Publish` 三段帧（Method + Header + 若干 Body）按 Channel 状态机严格组装，对错序或超 `frame_max` 的帧返回对应通道/连接错误码；2）全类型 Exchange 路由引擎：支持 `direct`、`fanout`、`headers`（`x-match=all/any`）以及基于分层单词 Trie 树的 `topic` 路由（精确匹配 `*` 单段与 `#` 零或多段通配符，防止 `#.#` 类模式引发指数回溯），同时支持 Alternate Exchange（无路由命中兜底）与 Exchange-to-Exchange（E2E）多跳绑定并自动去重（同一消息经多条绑定路径到达同一 Queue 仅入队一次，同时阻断 E2E 循环拓扑）；3）死信转发（DLX）与 `x-death` 头累计：当消息被 `nack(requeue=false)`、队列满溢或队列头 TTL 过期时，将其转发至目标 DLX 并按规范更新 `x-death` 数组计数；精确检测自动死信环路（消息未经人工拒绝而连续经由已访问队列形成的周期死信循环）并安全丢弃防无限放大。测试须覆盖多 Channel 帧交错组装、复杂 `*`/`#` 路由与 E2E 防重/防环、以及自动死信循环拦截。

# amqplite

可嵌入的 C++17 AMQP 0-9-1 代理内核库：帧编解码、流式多通道重组、全类型
Exchange 路由与死信生命周期管理。零第三方依赖，仅使用 C++ 标准库；以
`-Wall -Wextra -Wconversion -Werror -Wpedantic` 编译。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

产物为静态库 `libamqplite.a`，嵌入时直接链接并 `#include
"amqplite/amqplite.hpp"` 即可。

## 模块结构

- `include/amqplite/frame.hpp` / `src/frame.cpp`
  - `ByteWriter`/`ByteReader`：严格大端原语与 AMQP Field Table/Array 编解码。
  - `FrameWriter`/`FrameStreamReader`：Method/Content Header/Content
    Body/Heartbeat 帧编解码，7 字节帧头 + 载荷 + `0xCE` 结束符校验；
    流式接口接受任意分片，载荷超 `frame_max` 返回连接级 501。
  - `FrameAssembler`：按 Channel 维护 `Idle -> AwaitHeader -> AwaitBody`
    状态机，严格组装 `Basic.Publish` 三段帧；Header/Body 错序返回通道级
    503，Body 超出声明长度返回 311，Heartbeat 必须在 Channel 0。
- `include/amqplite/routing.hpp` / `src/routing.cpp`
  - `direct` / `fanout` / `headers`（`x-match=all|any`，`x-*` 键不参与匹配）
    / `topic` 四类 Exchange。
  - `TopicTrie`：按 `.` 分层的单词 Trie，`*` 匹配单段、`#` 匹配零或多段；
    递归对 `(节点, 单词下标)` 做备忘录，`#.#` 等模式保持多项式时间。
  - Alternate Exchange：Exchange 未命中任何 Queue 时兜底转发。
  - E2E 绑定：多跳遍历，全局 Queue 结果集天然去重；绑定建链时做可达性
    检查拒绝成环，发布时再以访问集兜底阻断循环。
- `include/amqplite/broker.hpp` / `src/broker.cpp`
  - 队列 `x-max-length`（溢出丢头并死信）、`x-message-ttl` 与每消息
    `expiration` TTL（取较小者，仅检查队头）。
  - 死信原因 `rejected` / `maxlen` / `expired`，转发至
    `x-dead-letter-exchange`，路由键缺省沿用原键。
  - 按 RabbitMQ 语义累计 `x-death` 数组（同 queue+reason 递增 `count`，
    否则前插新条目）并写 `x-first-death-*`。
  - 自动死信环路检测：自动死信（溢出/TTL）携带已访问 Queue 集合，重复
    访问即安全丢弃；人工 `nack(requeue=false)` 重置该集合。

## 快速示例

```cpp
#include "amqplite/amqplite.hpp"
using namespace amqplite;

FrameAssembler assembler;                       // 字节流 -> 完整消息
std::vector<ChannelEvent> events;
assembler.feed_bytes(wire.data(), wire.size(), events);

Broker broker;
broker.router().declare_exchange(
    ExchangeSpec{"work", ExchangeType::kTopic, "", false});
QueueOptions opts;
opts.message_ttl_ms = 1000;
opts.dead_letter_exchange = "dlx";
broker.declare_queue("work.q", opts);
broker.router().bind_queue("work", "work.q", "orders.#");
broker.publish("work", "orders.eu", BasicProperties{}, body);
```
