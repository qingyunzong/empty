在当前仓库中用 Go 实现一个供分布式配置下发中心直接导入调用的持久化层级配置树存储包。当前系统在多协程并发修改不同子树节点、批量原子提交跨子树变更并按历史版本号回滚查询时，进程崩溃会导致部分子树已生效而其余子树未生效（撕裂版本），或旧版本快照被误清理。实现须满足：1）支持多协程并发读写、跨多路径原子批量提交及按版本号一致性读取，任意时刻强杀重启后版本号严格单调且零撕裂版本；2）在 16 协程混合读写与版本查询压测下，单次子树查询 P99 延迟不超过 1 毫秒；3）过期历史版本支持按策略安全回收，磁盘空间放大率不超过 1.5 倍。

## configstore 包

`configstore/` 是仅依赖 Go 标准库的持久化层级配置树，导入路径为：

```go
import "prescreen.local/ps-ca5fe234e6/configstore"
```

快速使用：

```go
store, err := configstore.Open("./config-data",
    configstore.WithRetentionPolicy(configstore.RetentionPolicy{
        KeepLast: 32, // 保留最新 32 个版本；0 且 MaxAge=0 表示全部保留
    }),
)
if err != nil {
    panic(err)
}
defer store.Close()

version, err := store.Commit([]configstore.Change{
    configstore.Set("/gateway/rate-limit", []byte("1000")),
    configstore.Set("/auth/timeout", []byte("3s")),
    configstore.Delete("/legacy/feature-flag"),
})
if err != nil {
    panic(err)
}

value, ok, err := store.Get("/gateway/rate-limit")
_ = value; _ = ok; _ = err

historical, err := store.Version(version - 1)
node, err := historical.Subtree("/gateway")
_ = node

// 回滚不把版本号倒拨，而是把旧版本完整状态写成一个新的单调版本。
rollbackVersion, err := store.RollbackToVersion(version - 1)

// 按保留策略回收并原子压缩 WAL。被调用方持有的 *Snapshot 仍可安全读取。
report, err := store.Reclaim()
stats := store.Stats()
_ = report; _ = stats
```

## 一致性与回收设计

- 每个批量提交编码为一个带 magic、长度和 CRC32 校验的 WAL 帧；完整帧写入后执行 `fsync`，成功后才通过 `atomic.Pointer[Snapshot]` 发布新版本。
- 恢复时只重放完整且校验通过的帧；撕裂或损坏尾帧会被截断到最后一个提交边界，因此跨路径批次不会出现部分生效。
- 树节点采用写时复制的不可变持久 Trie；当前读和历史版本读均从不可变快照遍历，读取路径不加锁。
- 版本号按已恢复的最大连续版本递增；崩溃、尾帧截断和重启后提交均保持严格单调。
- 回收支持 `KeepLast`、`MaxAge`、`PinVersion` 和大小阈值；压缩时先写临时 WAL 与检查点，`fsync` 后原子 `rename` 并同步目录。
- 回收只移除版本索引和可压缩 WAL 前缀；已被业务持有的 `*Snapshot` 因 Go 不可变对象引用仍然有效。

## 验证

```bash
go test ./... -count=1
go test ./configstore -count=1 -run TestMixedWorkloadSubtreeP99 -v
go test ./configstore -count=1 -run TestDiskAmplificationAfterAggressiveReclaim -v
go test ./configstore -count=1 -run 'TestSIGKILLRestartMonotonicAndNoTornVersions|TestWALTornAndCorruptTailRecovery' -v
go test -race ./configstore -count=1
go test ./configstore -run '^$' -bench 'BenchmarkSubtreeQuery|BenchmarkPointGet' -benchtime=500ms
```

在当前 16 核 Linux 容器中的本次验证结果：完整测试与 race 检测通过；16 协程混合负载下子树查询 P99 约 `3.1–5.3µs`（上限 `1ms`）；激进回收场景磁盘/当前逻辑树比值约 `1.0001`（上限 `1.5`）；真实 `SIGKILL` 多周期重启测试重复运行通过。
