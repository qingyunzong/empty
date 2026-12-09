# segmentpool

可导入的 Go 预写段池：预热段状态标签隔离、零毛刺段切换、启动空白段自动甄别清理。

```go
import "prescreen.local/ps-7b16d6f170"
```

包名是 `segmentpool`。模块要求 Go 1.22。

## 核心保证

- **热路径不做新建/清零**：后台先把备用段 `fallocate`、写纪元头并 `fsync`，再以 `.ready` 状态标签发布。切段时只做原子 `rename` 和已打开句柄切换。
- **状态标签隔离**：预热文件位于 `root/.pool/`，文件名带 `warming` / `ready` 状态；日志段只位于 `root/segments/`。扫描器只把 `segments` 命名空间里的文件当作段。
- **空白段不等于合法空尾**：只有魔法、序号、版本、数据起点和 CRC 全部有效的活动纪元头才是段。零填充文件、无头文件、池头滞留文件、撕裂头都不会被当作“合法空尾”，也不会让启动失败。
- **启动清理不中断**：空白文件删除；撕裂/无法证明的文件移入 `root/quarantine/`；未完成 `warming` 文件删除；过期 `.ready` 文件清理；序号缺口只报告，不中止。
- **掉电窗口可恢复**：若切段 `rename` 已写目录但内容未持久，重启看到的是有效头或可识别的池头，不会是语义不明的空白段。若 `rename` 丢失但记录已写到池文件，重启会把该 `ready` 文件提升为正式段，保留记录。

## 目录布局

```text
root/
  LOCK                         # flock 单写者锁
  segments/
    seg-000000000001.log       # 已发布段，唯一被扫描的日志命名空间
  .pool/
    seg-000000000002-<nonce>.warming
    seg-000000000003-<nonce>.ready
  quarantine/                  # 无法证明完整性的残留文件
```

段头固定 4096 字节，记录从 4096 开始。记录帧 16 字节（magic、长度、CRC32C、保留位），尾部零区表示预分配但未写入的区域。

## 使用

```go
cfg := segmentpool.Config{
	Dir:            "/var/lib/engine/wal",
	SegmentSize:    64 << 20,
	PoolTarget:     4,          // 后台保持 4 个 ready 段
	SpareWait:      50 * time.Millisecond,
	RefillInterval: 10 * time.Millisecond,
}

p, report, err := segmentpool.OpenWithRecovery(cfg)
if err != nil {
	return err
}
defer p.Close()
for _, action := range report.Actions {
	log.Printf("recovery: %+v", action)
}

// 需要零毛刺时，先让池预热完成。
ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
defer cancel()
if err := p.WaitForReady(ctx, cfg.PoolTarget); err != nil {
	return err
}

pos, err := p.Append([]byte("record"))
if err != nil {
	return err
}

res, err := p.Rollover()
if err != nil {
	return err
}
if !res.UsedPrewarmed || res.SynchronousFallback {
	log.Printf("spare miss, rollover was synchronous: %+v", res)
}

_ = pos
```

`Append` / `AppendContext` 并发安全；段满时自动切段。`Rollover` 可以显式切段。`Replay` 按段序号重放记录，`Sync` 做显式持久化屏障，`Stats` / `Spares` / `Recovery` 提供运行状态。

## 掉电语义

`Rollover` 默认不阻塞目录 `fsync`，而是合并到后台 worker，因此热路径只有 `rename`；调用 `Sync` 或 `SyncDirsOnRollover: true` 可获得同步目录持久化。任何时刻掉电：

| 掉电窗口 | 磁盘残留 | 重启处理 |
| --- | --- | --- |
| `warming` 分配/清零/写头 | `.warming` | 删除，后台重建 |
| `ready` 已发布，尚未切段 | `.ready` | 保留为未来备用段 |
| `rename` 前 | `.ready` | 保留或按序号复用 |
| `rename` 后、目录未持久 | `.ready` 或正式段 | 两种名字都带有效头；池侧带记录则提升为段 |
| 正式段尾部撕裂 | 有效头 + 坏记录尾 | 截断到最后完整记录 |
| 启动遇到空白热备段 | 零填充/无头文件 | 删除，绝不当作合法空尾 |
| 启动遇到池头滞留 | 可识别池头 | 从日志命名空间删除 |

打开只在根目录不可写、锁冲突（`ErrLocked`）或无法建立可用活动段时返回错误。单个残留段的清理失败会作为 `RecoveryWarning` 记录在报告中，不会阻断启动。

## 零毛刺配置

- `PoolTarget > 0`：持续预热。
- `RequirePrewarmed: true`：池耗尽时不退化为同步新建，返回 `ErrNoSpare`。
- `SyncOnAppend: false`（默认）：追加不逐条 `fsync`。
- `SyncDirsOnRollover: false`（默认）：切段目录同步在后台完成。

## 验证

```sh
go test ./...
go test ./... -race
```

测试覆盖空白段、池头滞留、撕裂头、掉电丢失 `rename`、尾部撕裂、序号缺口、预热文件复用、并发追加/切段/关闭，以及零毛刺切段的 inode 不变性。
