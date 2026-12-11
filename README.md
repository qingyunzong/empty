# 持久化并发事件去重账本

`package dedup` 是一个可直接导入的 Go 包，用于多协程事件接入节点的去重账本：

- 同一业务键在一个未过期窗口内只允许一次 `Allow` 成功。
- 判重、写入、过期堆更新在同一分片锁内完成，过期淘汰不会误删刚续期或刚写入的活跃键。
- WAL 使用 CRC-32C 帧和严格递增序列号；启动时校验到最后一个完整记录，坏尾自动截断。
- 默认 `AckDurable`：`Allow` 在对应 WAL 记录写入并 `fsync` 后才返回成功。
- 多个并发写入共享一次组提交 `fsync`，兼顾持久性与吞吐。
- 快照原子替换并按序列号覆盖 WAL 前缀；压缩过程中任意位置断电都能恢复到一致状态。

模块导入路径：

```go
import dedup "prescreen.local/ps-2036cec213"
```

## 快速使用

```go
package main

import (
	"log"
	"time"

	dedup "prescreen.local/ps-2036cec213"
)

func main() {
	ledger, err := dedup.Open(
		"/var/lib/event-gateway/dedup",
		dedup.WithShards(64),
	)
	if err != nil {
		log.Fatal(err)
	}
	defer ledger.Close()

	key := "order:20261212:42"
	expires := time.Now().Add(24 * time.Hour)

	accepted, err := ledger.Allow(key, expires)
	if err != nil {
		log.Fatal(err)
	}
	if accepted {
		// 首次放行，记录已持久化。
	}

	duplicate := ledger.Seen(key)
	_ = duplicate

	// 滑动续期只延长、不缩短。
	_, _ = ledger.Renew(key, time.Now().Add(48*time.Hour))

	// 显式删除会写入墓碑，重启后不会复活。
	_, _ = ledger.Delete(key)
}
```

`Open` 的参数是目录而不是文件。目录内包含 WAL、快照和进程锁文件；同一目录同一时刻只允许一个进程打开。

## 主要 API

```go
func Open(dir string, opts ...Option) (*Ledger, error)
func OpenWithOptions(dir string, opts Options) (*Ledger, error)

func (l *Ledger) Allow(key string, expiresAt time.Time) (bool, error)
func (l *Ledger) AllowAt(key string, expiresAt, now time.Time) (bool, error)
func (l *Ledger) AllowBatch(items []BatchItem) ([]bool, error)
func (l *Ledger) AllowBatchAt(items []BatchItem, now time.Time) ([]bool, error)
func (l *Ledger) Seen(key string) bool
func (l *Ledger) SeenAt(key string, now time.Time) bool
func (l *Ledger) IsDuplicate(key string) (bool, error)
func (l *Ledger) Renew(key string, expiresAt time.Time) (bool, error)
func (l *Ledger) Delete(key string) (bool, error)
func (l *Ledger) Sweep(now time.Time) int
func (l *Ledger) Compact() error
func (l *Ledger) Stats() Stats
func (l *Ledger) Close() error
```

`Allow` 返回 `true` 表示该键此前不存在或已过期，且新状态已经按当前确认模式持久化。`expiresAt.IsZero()` 表示永不过期；过期时间等于当前时间即视为已过期。

## 并发与窗口语义

每个分片拥有一把互斥锁、一个 `map[string]*entry` 和一个以绝对过期时间排序的堆：

1. `Allow` 在分片锁内完成“检查是否活跃 → 追加 WAL → 更新 map 和堆”。
2. 同一键的并发调用严格串行，只有一个协程能写入并返回 `true`。
3. `Sweep` 在同一个分片锁内只弹出 `deadline <= now` 的节点。
4. `Renew` 原地更新唯一堆节点并 `heap.Fix`，不会留下可误删新窗口的陈旧堆节点。
5. `Len`/`Stats` 统计前先按当前时间淘汰，不把已过期但尚未扫描的键计入活跃数。

因此判重、续期、删除和过期淘汰之间不存在检查后使用或重复删除竞态。

## 落盘与断电恢复

WAL 记录格式：

```text
[payload length u32][CRC-32C u32][op u8][seq u64][expiresAt i64][key length u32][key bytes]
```

恢复规则：

- 文件头保存 WAL 起始序列号。
- 每条记录必须 CRC 正确且序列号连续，否则从该记录起点截断。
- 半条记录、半截长度头、随机垃圾尾都只影响无效尾部，进程仍可启动并继续追加。
- 快照保存其覆盖的 WAL 序列号；恢复时跳过 `seq <= snapshot.seq` 的旧记录。
- 压缩先写临时快照并 `fsync`，再原子改名；之后轮转 WAL。
- 保留上一代快照和上一代 WAL。当前快照损坏时，可从上一代快照和两代 WAL 重建；若快照全部丢失但 WAL 从序列 0 完整保留，也可直接全量重放。
- 如果历史确有无法补齐的序列缺口，`Open` 返回 `ErrIncompleteHistory`，不会带着可能重复放行的状态继续服务。

默认的 `AckDurable` 是唯一能保证真实断电后已确认事件不重复放行的模式：

- `AckDurable`：等待 `fsync`，默认。
- `AckWritten`：等待写入操作系统页缓存，能抵抗进程被杀，但不能抵抗整机断电。
- `AckBuffered`：只进入组提交缓冲区，仅适合可从上上游重放事件的测量场景。

## 性能

基准环境：Intel i7-1360P，Linux，Go 1.27，`-cpu=1`，预生成业务键，不含测试侧键拼接成本。

| 场景 | 延迟 | 单核吞吐 |
|---|---:|---:|
| `SeenAt` 命中 | 约 42–58 ns | 约 1700–2400 万次/秒 |
| `AllowAt` 重复键 | 约 42–47 ns | 约 2100–2400 万次/秒 |
| `AllowAt` 唯一键，重复键为 0，`AckBuffered` | 约 0.75–1.25 µs | 约 80–130 万次/秒 |
| `AllowBatchAt` 唯一键，默认 `AckDurable`，32768/批 | 约 1.0–1.35 µs/事件 | 约 75–100 万次/秒 |

复现：

```bash
go test -run '^$' -bench 'Benchmark(SeenParallel|AllowDuplicate|AllowUniqueBufferedPreparedKeys|AllowBatchDurable)$' \
  -benchtime=3s -cpu=1 -count=3
```

判重热路径显著高于 70 万次/秒；`AllowBatchAt` 在默认 `AckDurable` 下也超过 70 万次/秒。批大小决定 `fsync` 摊销程度，接入层可按最大允许延迟选择批大小。逐条 `Allow` 的确认延迟还包含设备 `fsync` 时间：单生产者逐条同步确认在物理上受磁盘同步延迟限制；并发生产者通过组提交把一次 `fsync` 分摊给同批次所有事件，批量接口则显式利用这一机制。

## 压缩与容量

- 默认 `MaxLogBytes = 1 GiB`，WAL 达到阈值后由后台维护协程触发 `Compact`。
- 也可手动调用 `Compact` 控制维护窗口。
- 快照只保存压缩时刻仍活跃的键，已过期键不会再占用快照空间。
- WAL 保留当前代和上一代，磁盘占用有界。

## 验证

```bash
go test ./...
go test -race ./...
```

测试覆盖：

- 同键 128 协程并发只放行一次。
- 续期与滑动淘汰并发执行不误删活跃键。
- WAL 垃圾尾、半记录、半长度头启动截断恢复。
- `SIGKILL` 后所有已确认键存在且不会被再次放行。
- 快照压缩、两代快照回退、快照全损后 WAL 全量重建。
- 随机 Allow/Renew/Delete/Sweep/Compact/重启的模型对照。
