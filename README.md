# doublebuf — 双缓冲交替持久化协调包

`doublebuf` 是一个面向写入密集场景的 Go 键值存储包，围绕「双写缓冲交替 + 单线程有序落盘 +
精确水位背压 + 崩溃可重放」构建。

## 架构

### 双缓冲无锁切换
- 前端是一个可追加的活动缓冲 `buffer`，写协程在 `switchMu` 串行化下追加并分配单调 LSN。
- 缓冲达到字节/条数阈值或定时器到期时被 seal，并通过 `atomic.Pointer` 原子安装新缓冲。
- 读路径 `Get` 只跟随原子指针与只读快照，全程不获取写锁、不等待切换，也不被刷盘阻塞。
- seal 与入队在同一临界区完成，保证「已确认必入队」，杜绝缓冲被替换后记录脱离持久化队列。

### 平滑背压限流
- `memGate` 对每条写按其精确字节数在进入缓冲前计费，落盘或溢出后逐批返还。
- 越过 `HighWatermark` 进入阻塞态；只有用量降到 `LowWatermark` 以下才解除（迟滞），
  避免水位抖动。并发峰值被严格约束在 `HighWatermark + 写者数 × 单记录大小`。
- 支持 `context.Context` 取消，等待者通过单一看守协程唤醒，无协程泄漏。

### 有序落盘与故障保留
- 唯一后台 flusher 按入队顺序（即 LSN 顺序）写 WAL 段，保证严格有序。
- 每条批次是自带 CRC32 校验的自描述帧；磁盘瞬时错误时批次保留在内存队列中指数退避重试，
  出错段直接轮转新文件，绝不丢弃已确认数据。
- `Close` 先停止接收并 seal 残余活动缓冲，再由 flusher 排空；若落盘无法完成，则把完整队列
  溢出到 `pending/replay.wal`，下次 `Open` 时校验、去重并重放，实现零已确认写丢失。
- 突发断电只会撕裂文件最后一帧，扫描器在首个不完整/CRC 失败帧处安全停止。

## 目录布局

```
<dir>/
├── segments/
│   ├── wal-0000000000
│   └── wal-0000000001
└── pending/
    └── replay.wal        # 强制关闭时的完好队列，重放后删除
```

## 用法

```go
import "prescreen.local/ps-03f1208f1f/doublebuf"

store, err := doublebuf.Open("/var/lib/mystore", doublebuf.Options{
    BufferBytes:   4 << 20,
    HighWatermark: 64 << 20,
    LowWatermark:  45 << 20,
})
if err != nil { /* ... */ }

lsn, err := store.Put(ctx, "key", []byte("value")) // 背压下自动阻塞
val, lsn, ok := store.Get("key")                    // 无锁读，读己之写
err = store.Close(ctx)                              // 排空或溢出，零丢失
```

生产环境使用默认 OS 文件系统；测试可注入实现了 `FS`/`WALFile` 的故障盘
（见 `doublebuf/mockdisk`，支持慢盘延迟、瞬时错误计数与断电模拟）。

## 测试

```sh
go test ./...                 # 功能 + 故障注入
go test -race ./...           # 并发竞态检测
go test -count=5 ./doublebuf  # 多轮稳定性
```

覆盖的关键场景：
- `TestSlowDiskBackpressure`：慢盘抖动下内存峰值受控、阻塞可观测、零丢失。
- `TestTransientDiskErrorsRetried`：append/sync 失败后完好队列重试到成功。
- `TestForcedShutdownSpillAndReplay`：磁盘冻结 + 强制关闭，溢出日志重放零缺口。
- `TestSuddenPowerCut`：断电仅保留已 sync 前缀，恢复得到无损连续前缀。
- `TestConcurrentReadWriteRace`：`-race` 下读写并发与缓冲切换。
- `TestReadersNeverBlockOnSwitch`：刷盘卡顿期间读延迟远低于刷盘延迟。
- `TestOSFilesystemEndToEnd`：真实 OS 文件系统的关闭/重开持久化与 LSN 延续。
