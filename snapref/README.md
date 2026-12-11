# snapref — 崩溃安全的持久化快照视图引用包

`snapref` 为本地分析型存储层提供「全局提交版本号 + 只读快照视图注册/释放 + 安全回收水位」
的持久化协调能力。多协程高并发下零竞态，任意时刻被 SIGKILL，重启后版本水位与活跃视图
严格守恒，不会出现活跃视图指向已回收版本、版本回退或日志尾部半写报错。

## 解决的三个崩溃问题

1. **活跃视图指向已回收版本** —— 回收水位先在原子检查点中持久化并 fsync，之后才允许
   调用用户的物理回收器。任何低于水位的视图，其释放记录必然已经先于水位持久化，因此重启
   重建出的活跃视图版本永远 `>= 安全水位`，对应数据不可能已被删除。
2. **版本单调性破坏** —— 全局版本只增不减；恢复时以最高持久化值为基线，仅接受严格更大的
   推进帧，版本号永不复用。崩溃丢失的只是「尚未 fsync 的最新推进」，已持久化版本绝不回退。
3. **尾部半写报错** —— 每个日志帧和检查点都带 CRC32，日志帧为定长 20 字节。恢复时流式
   扫描，遇到任何不完整或校验失败的尾部，原子截断到最后一个完整帧，存储永远可正常打开。

## 磁盘布局

```
<dir>/
  journal.log      追加日志，定长 CRC 帧（组提交批量写 + fsync）
  checkpoint.ckp   全量快照（临时文件 + fsync + 原子 rename + 目录 fsync）
  checkpoint.tmp   检查点写入中的临时文件（崩溃残留可忽略/覆盖）
```

- 日志帧固定 20 字节：`magic(4)|type(1)|reserved(3)|arg(8)|crc32(4)`。
  注册视图用一对连续帧（视图 id、所钉版本）表达；推进与释放各一帧。
- 检查点含全局版本、持久化版本、安全水位、下一个视图 id 与全部活跃视图，并整体 CRC 保护。
- 日志超过 `MaxJournalBytes` 或调用 `Reclaim`/`Close` 时，做检查点并截断日志。

## 崩溃安全的关键时序（回收协议）

`Reclaim` 在 `commitMu` 串行化下执行：

1. 排空所有分片缓冲帧，单次 `write + fsync` 落盘；
2. 取最老活跃视图版本作为水位（无视图时取当前持久化全局版本）；
3. 先把含水位的检查点原子写好并 fsync，再截断日志；
4. **检查点完全持久化之后**，才在锁外调用用户 `Reclaimer.ReclaimBelow(watermark)`。

因此 SIGKILL 若发生在物理删除期间，重启后：水位已持久化，而所有存活视图版本都不低于水位，
被删的只是无人引用的旧版本；删除中途的残留段也无害，下次回收幂等清理。

## 并发与性能模型

- 视图表与待写帧按 `Shards`（默认 16，须为 2 的幂）分片，热路径只竞争单分片互斥锁。
- `Bump` / `Advance` / `Register` / `Release` 在调用协程上**不触碰文件系统**，只做
  分片锁 + map + 切片追加；由后台单写协程按 `FlushInterval` 组提交。
- 热路径零堆分配，分片缓冲预分配并以双缓冲复用，避免扩容拷贝与 GC 抖动。

实测（`GOMAXPROCS=1`，i7-1360P，`go test -bench=.`）：

| 基准（单核） | 吞吐 | 每操作分配 |
| --- | --- | --- |
| `BenchmarkBump`（推进版本） | ~2000 万 ops/s | 0 allocs |
| `BenchmarkRegisterRelease`（注册+释放） | ~570 万 ops/s | 0 allocs |
| `BenchmarkMixedSingleGoroutine`（推进+注册+释放） | ~460 万 ops/s | 0 allocs |

远超单核 80 万 ops/s 的要求。注意这是缓冲热路径吞吐；`Sync`/`Reclaim` 受真实磁盘
fsync 延迟约束，按组提交摊销，不应放在每个操作的关键路径上。

## 快速上手

```go
mgr, _ := snapref.Open(snapref.Options{Directory: "/var/lib/analytic/meta"})
defer mgr.Close()

v, _ := mgr.Bump()           // 推进全局提交版本
view, _ := mgr.Register()    // 在当前版本钉住只读视图
defer view.Release()

// 物理回收：水位先持久化，再删数据（r 实现 snapref.Reclaimer）
watermark, err := mgr.Reclaim(r)
```

与段存储配合见 `segstore` 子包：`segstore.Store.ReclaimBelow` 直接实现 `snapref.Reclaimer`，
按版本号删除段文件，删除可中断、可重试。

## 持久化语义边界

- 普通 `Bump/Register/Release` 先进入内存缓冲，默认 10ms 内由后台组提交落盘；需要强同步时
  显式调用 `Sync()`。崩溃最多丢失尚在缓冲、从未 fsync 的操作，但**已持久化状态的所有守恒
  不变量始终成立**。
- `Reclaim` 本身是强同步的：返回时水位已持久化，随后的数据删除才被允许。
- 视图 id 全局唯一且永不复用，因此重复 `Release` 与陈旧句柄返回 `ErrReleased`，不会误伤
  新视图。

## 测试与验证

- `go test ./... -count=1`：功能、水位守恒、半写/坏帧截断、并发竞态、检查点压缩重放。
- `go test -race ./...`：零数据竞争。
- `snapref/testdata/crashagent`：真实 `SIGKILL` 驱动程序；`crash_integration_test.go`
  多轮在注册/刷盘/回收阶段强杀并重启，断言全局版本与水位单调不回退、每个存活视图的段都
  存在、无活跃视图引用低于水位的版本。
- `go test -run='^$' -bench=. ./snapref/`：性能基准。
