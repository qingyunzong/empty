骨干网路由采集器在同步全网 BGP-4 邻居流时，现有解析器遇到损坏十六字节同步标记、超限报文长度、撤销路由与路径属性长度之和越界、扩展长度标志位与实际字节数矛盾或截断前缀位长时，容易出现越界恐慌或错误污染本地路由视图。

请为该骨干网路由采集器在当前仓库用 Go 实现一个可直接导入调用的 BGP-4 流式编解码包，满足以下验收目标：
1. 完整支持 OPEN、UPDATE、NOTIFICATION、KEEPALIVE 报文及常见路径属性和前缀列表的解码与往返编码，对非法标记、长度越界、前缀位长超规、重复冲突属性及截断编码稳定拒绝且零崩溃。
2. 连续字节流按整块、随机分片与逐字节输入时的解析产出和拒绝点完全一致，多邻居会话并发解码通过竞态检查。
3. 单会话工作内存严格受限于可配置上限（默认不超过四兆字节），单核解析连续混合 BGP 报文流时吞吐稳定达到每秒二十万帧以上，并提供覆盖异常边界、分片等价、并发与性能基准的测试。

## 实现：`bgp` 包

`bgp/` 目录提供可直接导入的 BGP-4 (RFC 4271) 流式编解码包：

```go
d := bgp.NewDecoder() // 默认：单报文 ≤ 4096 字节，会话缓冲 ≤ 4 MiB
msgs, err := d.Feed(chunk) // 任意分片喂入；出错后会话进入粘性失败态
wire, err := bgp.Marshal(msg) // 往返编码
```

- 报文：`Open` / `Update` / `Notification` / `Keepalive`。
- 路径属性：ORIGIN、AS_PATH、NEXT_HOP、MED、LOCAL_PREF、ATOMIC_AGGREGATE、
  AGGREGATOR、COMMUNITIES、MP_REACH/MP_UNREACH_NLRI，未知属性以 `RawAttr` 原样保留。
- 防御：非法标记、长度越界、扩展长度标志矛盾、前缀位长超规、重复属性、
 缺失必备属性、截断编码均以哨兵错误稳定拒绝，零恐慌。
- 内存：`WithMaxMessageSize` / `WithMaxBufferSize` 可配置，默认缓冲上限 4 MiB。

测试与基准：

```sh
go test ./bgp/            # 异常边界 + 分片等价 + 并发
go test -race ./bgp/      # 竞态检查
go test -run '^$' -bench . ./bgp/  # 吞吐基准（混合流约 90 万帧/秒）
```
