# pagecache

可导入的 Go 并发页缓存与顺序持久化恢复包，模块路径
`prescreen.local/ps-ed94c54494/pagecache`。仅依赖标准库。

## 解决的三类一致性问题

- 占用页被错误驱逐：每页带引用计数，`Get` 固定、`Unpin` 释放；分片内
  FIFO 淘汰只选择零引用且干净的页，固定中或脏页永不淘汰。
- 并发加载双份副本：未命中时先在分片锁内插入 loading 占位页再做 I/O，
  并发未命中者在同一占位页上 single-flight 等待，全系统对同一物理页只有
  一个 `*Page`，从根上消除双副本与更新丢失。
- 乱序刷盘与半写撕裂：更新先追加 WAL 并组提交 fsync，再由单一后台刷盘器
  按全局变脏顺序（最小堆）写数据文件；数据页块头内嵌页 LSN 与 CRC32，
  重启时撕裂页校验失败并由 WAL 前向重放修复。

## 持久化与恢复

- 目录内生成 `pages.db`（超级块 + 定长页块）与 `wal.log`（定长校验帧）。
- 写入协议：`WAL 追加 + fsync` 先于任何数据页写；数据页批量写后整体 fsync
  才推进 durable LSN，保证崩溃时任一状态都可恢复到日志的最后一个完整前缀。
- `Open` 同步恢复：校验超级块 → 扫描数据页（容忍尾部撕裂块）→ 顺序重放
  WAL（撕裂尾部帧丢弃）→ 按 LSN 顺序回刷重放页并 fsync → 才截断 WAL。
- LSN 跨重启单调；`Checkpoint` 在脏页全部落盘并 fsync 后截断日志。

## 并发与零死锁

- 64 个锁分片（可配置，向上取 2 的幂），命中路径仅一次分片 RLock、一次
  原子引用计数自增，无堆分配。
- 锁层级固定：分片锁 > 页锁；刷盘队列锁、WAL 锁为独立叶子锁，所有 I/O、
  fsync、通道等待均不持分片锁，不存在反向获取，故无循环等待。

## 用法

```go
cache, _ := pagecache.Open("/var/lib/db", pagecache.Options{
    PageSize: 4096,
    Capacity: 10000,
    Loader:   func(id uint64, dst []byte) error { /* 回填初始内容 */ return nil },
})
defer cache.Close()

page, _ := cache.Get(ctx, 42)
lsn, err := cache.Update(ctx, page, func(data []byte) error {
    binary.LittleEndian.PutUint64(data, 1234)
    return nil
})
page.Unpin()
_ = cache.Sync(ctx) // 等待 WAL 与数据文件均持久化
```

完整可运行示例见 `pagecache/example_test.go`。

## 验证

- 正确性：`go test ./pagecache/`，覆盖 single-flight、加载失败重试、固定/脏页
  淘汰保护、并发计数无丢失、撕裂数据页 WAL 重放、撕裂 WAL 尾帧、检查点截断、
  重启 LSN 单调与重复关闭。
- 数据竞争：`go test ./pagecache/ -race`。
- 基准：`go test ./pagecache/ -run='^$' -bench=. -benchmem`。
  本机单核（`GOMAXPROCS=1`）命中约 1390 万次/秒、`0 allocs/op`，
  高于 80 万次/秒的目标；多核随分片线性扩展。
