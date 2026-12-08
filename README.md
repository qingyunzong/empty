# autopath：嵌入式 DNS 搜索路径短路内核

Kubernetes 工作负载常用的 `ndots:5` 加多级 `resolv.conf` 搜索域，会让一次外部域名解析
产生 4～6 次客户端往返。CoreDNS 的 `autopath` 插件在服务端识别“已经被搜索域展开”的查询，
替客户端继续走完剩余搜索链，并用一条 CNAME 把原始查询名指向最终命中的全限定名，从而把
多次客户端查询压缩成一次响应。

本仓库提供一个**纯 C++17 标准库**实现的嵌入式内核，可直接挂在云原生 DNS 转发层中：

- DNS 线格式解析/构造（含压缩指针读取、长度/标签校验、严格畸形报文拒绝）
- Pod IP → 搜索域列表 + `ndots` 的注册表（IPv4/IPv6 地址规范化）
- 可插拔集群权威区：`A`/`AAAA`/`SRV`/`CNAME`、通配符、空非终结节点、NODATA/NXDOMAIN
- 可插拔上游解析器回调
- 服务端搜索链短路、CNAME 应答链合成、原查询 ID/标志回写
- CNAME 环路拦截、大小写不敏感匹配、253 字节域名上限
- 对照逐跳搜索的查询压降与响应等价测试

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

库目标为 `autopath`，测试可执行文件为 `autopath_tests`。代码只依赖 C++17 标准库，不依赖
POSIX socket、Boost、libevent 或任何 DNS 库。

## 快速使用

```cpp
#include "autopath/engine.hpp"

using namespace autopath;

SearchPathRegistry registry;
SearchConfig config;
config.ndots = 5;
config.search_domains = {
    "ns.svc.cluster.local",
    "svc.cluster.local",
    "cluster.local",
    "", // 根域/外部候选，也可写成 "."
};
registry.set("10.0.0.10", config);

ZoneStore zones({"cluster.local"});
zones.add_record(dns::Record::a("web.ns.svc.cluster.local", "10.0.0.1"));
zones.add_record(dns::Record::cname("alias.ns.svc.cluster.local",
                                    "web.ns.svc.cluster.local"));
zones.add_record(dns::Record::a("*.ns.svc.cluster.local", "10.9.9.9"));

UpstreamResolver upstream =
    [](const std::string& name, std::uint16_t type, std::uint16_t) -> UpstreamAnswer {
        if (name == "api.example.com" && type == dns::TypeA) {
            return {dns::Rcode::NoError,
                    {dns::Record::a(name, "203.0.113.7")}};
        }
        return {dns::Rcode::NxDomain, {}};
    };

AutopathEngine engine(registry, zones, upstream);

// packet 为收到的原始 DNS 查询字节；source_ip 为来源 Pod IP。
HandleResult result = engine.handle(packet, "10.0.0.10");
if (result.status == HandleStatus::Malformed) {
    // result.dropped == true，result.response 为空；不要调用上游。
} else {
    // result.response 为可直接回写的标准 DNS 响应。
}
```

## 状态机语义

### 客户端等价搜索链

`build_search_candidates(base, config)` 按 `resolv.conf(5)` 的 `ndots` 规则生成候选顺序：

- `base` 的点数 `< ndots`：先逐个追加搜索域，最后尝试 `base` 本身；
- `base` 的点数 `>= ndots`：先尝试 `base` 本身，再逐个追加搜索域；
- 根域候选（`base` 自身）始终存在且只出现一次；
- 重复搜索域去重；展开后超过 253 字节的候选直接跳过。

### 收到查询

1. 严格解析标准 DNS 查询：`QR=0`、`OPCODE=0`、`QDCOUNT=1`、无 Answer/Authority 段，
   名称/标签长度合法、压缩指针必须指向前方。任何畸形报文记为 `Malformed` 并丢弃，
   **不会调用权威区或上游**。
2. 来源 IP 未命中注册表，或 `QCLASS != IN`，或 QTYPE 不是 `A/AAAA/SRV/CNAME`：
   走普通权威区/上游解析，不做搜索重写。
3. 来源命中且查询名命中某个非根搜索后缀时：
   - 从命中的后缀反推 base，并在客户端搜索链中定位当前查询名的位置；
   - 先解析当前查询名本身；若返回非 NXDOMAIN，直接应答（内部权威区命中时不合成 CNAME）；
   - 若为 NXDOMAIN，按序解析剩余候选（含根域/base）；首个非 NXDOMAIN 候选胜出；
   - 胜出候选不是原始查询名时，合成
     `原查询名 CNAME 胜出候选`，并附上候选自身的 CNAME 链与终端 RRset；
   - 全部 NXDOMAIN 时返回终态 NXDOMAIN，Question 保留**原始查询名**，避免客户端误判。
4. 查询名没有命中搜索后缀时：
   - 内部权威区命中则直接应答（包括 NXDOMAIN/NODATA）；
   - 非内部且 `点数 < ndots` 时，服务端直接遍历完整客户端搜索链（便于裸短名一次应答）；
   - 非内部且 `点数 >= ndots` 时，先解析原查询名，NXDOMAIN 后再遍历搜索链。

“首个成功候选”遵循 CoreDNS 语义：**首个非 NXDOMAIN** 应答即终止；NODATA（NOERROR、
无目标 RRset）也算非 NXDOMAIN。`SERVFAIL` 与 CNAME 环路立即终止为 SERVFAIL。

### 响应回写

- 保留请求 ID、opcode、`RD`、`CD`；
- 设置 `QR`，按需设置 `AA`，递归服务设置 `RA`；
- Question 段保留原始查询名大小写；
- 合成 CNAME 的 owner 使用原始查询名，target 为规范化小写 FQDN；
- 内部权威数据置 `AA`；落入上游的终端数据不置 `AA`；
- 输出不使用名称压缩，但解析器完整支持读取压缩指针。

## 模块接口

- `autopath::dns`：`parse_query` / `parse_message` / `encode_query` / `encode_response`、
  `Record` 构造函数、名称规范化与长度校验。
- `autopath::IpAddress`：纯标准库 IPv4/IPv6 解析与规范化文本。
- `autopath::SearchPathRegistry`：Pod IP 到 `SearchConfig{search_domains, ndots}` 的映射。
- `autopath::ZoneStore`：权威区注册、通配符、CNAME 链、NODATA/NXDOMAIN 查询。
- `autopath::AutopathEngine`：完整搜索链状态机与响应合成。

`HandleResult` 除响应字节外还暴露：

- `rcode`、`backend_queries`、`candidates_tried`、`attempted_names`；
- `autopath_applied`、`synthesized_cname`、`base_name`、`resolved_name`。

这些字段便于指标采集和测试中直接核验查询压降。

## 明确边界

- 畸形查询按“拒收”处理：`status=Malformed`、`dropped=true`、无响应字节。调用方若希望
  回 FORMERR，可自行用请求 ID 生成。
- 查询中的 EDNS OPT 可被解析接受，但响应不回显 OPT；DNSSEC 验证不在本模块范围。
- 搜索后缀存在嵌套时，按搜索链中**最早匹配**的后缀恢复 base；这是 CoreDNS 式
  “查询名已带搜索域”场景下最可预测的恢复策略。
- `CNAME` 最大跳数由 `EngineOptions::max_cname_hops` 控制，默认 16；超限或成环返回
  SERVFAIL。
- 权威区当前聚焦需求中的 `A/AAAA/SRV/CNAME`（另支持 `TXT/NS/PTR` 的基本存储与输出）。

## 测试覆盖

`tests/test_main.cpp` 包含：

- 查询/响应线格式往返、压缩指针、EDNS 查询、253/254 字节边界、标签超限；
- 自指/前向压缩指针、保留标签、截断、尾随数据、QR/opcode/QDCOUNT 畸形拦截；
- IPv4/IPv6 规范化、Pod 映射、`ndots` 候选顺序；
- 精确记录、NODATA、NXDOMAIN、CNAME 链、CNAME 环、通配符、空非终结节点；
- 内部直接应答、首个搜索域 NXDOMAIN 后回落、任意搜索步短路、裸短名、外部根域命中；
- 全 NXDOMAIN 终态、大小写不敏感、AAAA/SRV、环路 SERVFAIL、ID/标志回写；
- 与逐跳搜索对照的终端 RRset 等价性和查询次数压降。
