# detsched — 确定性事务定序、依赖锁队列调度与重放验证

`detsched` 为多核确定性存储节点提供一个可导入的 Go 包，覆盖
“先定序持久化、再按依赖拓扑并发执行、崩溃后逐字节重放”的完整链路。

导入路径：`prescreen.local/ps-9b79329650/detsched`

## 核心保证

- **先日志后变更**：批事务通过 `Log.AppendBatch` 获得稠密、无空洞的全局序号，
  并以组提交方式持久化为不可变调度日志（`WithSync` 控制是否逐条 `fsync`），
  任何状态变更都发生在对应记录落盘之后。
- **依赖有向图（DAG）**：`BuildGraph` 仅依据声明的读写集与序号构造冲突边
  （WAW / RAW / WAR），读读不冲突；每条边都从低序号指向高序号，天然无环，
  等价于 per-key 的依赖锁队列。
- **按边顺序提交**：`Scheduler` 用固定协程池 + 就绪队列，事务只有在全部前驱
  提交后才可运行，因此任意冲突对严格按序号先后提交，杜绝越序刷盘；无冲突
  事务完全并发。单协程走无锁快速路径，结果与多协程完全一致。
- **逐字节确定性重放**：日志格式不含时间戳/节点标识，状态快照按原始 key 字节
  排序后用固定小端编码。任意节点从同一日志起点、任意 worker 数重放，
  `Store.Snapshot()` 与 `Store.Digest()` 逐字节相同。
- **崩溃可判定**：每条记录带 CRC32C 校验和长度帧；崩溃产生的断尾返回
  `ErrTruncated` 并保留完整前缀，CRC 损坏/序号空洞为硬错误，不会静默分叉。

## 关键类型

- `Log` / `Record` / `KV`：不可变定序日志与记录。
- `BuildGraph` / `Graph`：读写集依赖 DAG（自定义无指针哈希表，避免 GC 扫描）。
- `Scheduler`：拓扑并发执行器，`OnCommit` 可观测提交顺序。
- `Store`：64 分片 KV 状态机，提供确定性 `Snapshot`/`Digest`。
- `Replay` / `ReplayRecords` / `VerifyReplay` / `ReadAll`：重放与一致性校验。

## 典型用法

```go
log, _ := detsched.OpenLog("seq.log")
recs, _ := log.AppendBatch(batch) // 定序 + 持久化
_ = log.Close()

store := detsched.NewStore()
detsched.NewScheduler(store, 8).Execute(recs) // 依赖拓扑并发执行

// 另一节点从同一日志重放，并与线上状态逐字节比对
snap, err := detsched.VerifyReplay("seq.log", 4, []int{1, 2, 8}, store.Snapshot())
```

## 验证命令

```sh
# 功能 + 并发（竞态检测，多轮）
go test -race ./detsched -count=3

# 单核排序/全流水线吞吐（要求 GOMAXPROCS=1）
GOMAXPROCS=1 go test ./detsched -run Throughput -v

# 基准
GOMAXPROCS=1 go test ./detsched -run '^$' -bench .
```

单核排序吞吐在参考机型上约 70 万–100 万 tx/s（门槛 40 万）；全流水线
（定序 + 建图 + 提交）门槛 30 万 tx/s，密集冲突语义由功能测试单独覆盖。
