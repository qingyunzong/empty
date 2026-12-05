MySQL 主从复制与数据库中间件在执行高可用主备切换、级联复制与多源汇聚时，完全依赖全局事务标识符集合（`Gtid_set`：`uuid:n1-n2:n3-n4,...`）来精确计算主备差异并定位 Binlog 回放起点。请基于 Go 标准库实现一个可嵌入数据库同步中间件的 GTID 集合代数与 Binlog 事件流位点协调包。实现要点：1）规范化 `Gtid_set` 解析器与集合运算：支持大小写不敏感 128 位 UUID、`1..2^63-1` 区间合并（相邻区间如 `1-5` 与 `6-10` 自动合并为 `1-10`，空区间或逆序区间报错）、以及精确的 `Add`、`Subtract`、`Union`、`Intersect`、`SubsetOf` 与按 UUID 字节序规范化字符串输出；2）主备握手与 `Previous_gtids` 快速文件剪枝：模拟主库多段 Binlog 文件（每文件头含 `Previous_gtids_log_event`），当备库携带自身 `gtid_executed` 发起复制请求时，自动检测 `gtid_purged` 缺失报错（`ER_MASTER_HAS_PURGED_REQUIRED_GTIDS`），并倒序扫描 `Previous_gtids` 精准跳过无需读取的旧文件，在目标文件中滤除备库已执行的全部事务（含多源环路下跳过 `server_uuid` 相同事件防死循环）；3）半同步/并行回放间隙追踪：当备库多线程乱序提交事务导致 `gtid_executed` 出现区间空洞时，正确记录空洞并在崩溃恢复与重新握手时补齐缺失事务。测试须覆盖复杂多 UUID 集合交并差、边界 `int64` 溢出拦截、文件级剪枝与多源环路防重放验证。

## 实现包

- `gtidset`：无外部依赖的 `Gtid_set` 解析、规范化、区间合并与集合代数。
- `replication`：内存 Binlog 文件、`Previous_gtids` 倒序剪枝、purge 错误、事件过滤、多源环路跳过和并行回放空洞恢复。

## 基本用法

```go
executed, err := gtidset.Parse("11111111-1111-1111-1111-111111111111:1-4")
if err != nil {
    return err
}

master, err := replication.NewMasterFromTransactions(serverUUID, transactions, 3)
if err != nil {
    return err
}

plan, err := master.Handshake(replication.HandshakeRequest{
    ReplicaUUID: replicaServerUUID,
    Executed:    executed,
})
if errors.Is(err, replication.ErrMasterHasPurgedRequiredGTIDs) {
    // err.(*replication.HandshakeError).Missing contains the required purged GTIDs.
}

for _, event := range plan.Pending {
    // Replay event.GTID and coordinate commit through GapTracker.
}
```

并行 worker 可使用 `replication.GapTracker` 记录 `Schedule`/`Commit`；崩溃后通过 `Snapshot`、`NewGapTrackerFromSnapshot` 和 `RecoverHandshake` 重新计算空洞与待回放事件。

## 验证

```sh
gofmt -w gtidset replication
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
```
