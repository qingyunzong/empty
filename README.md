# compilecache

`compilecache` 是纯标准库实现的 Go 持久化编译缓存目录包，保存“源文件哈希 -> 编译产物索引”，维护源单元到头文件/依赖键的反向边，并在头文件变更时执行传递级联失效。

## 核心保证

- 并发安全：读写使用 `sync.RWMutex`，变更串行提交；并发写入、查询和级联均通过 `go test -race`。
- 级联准确：反向依赖图 BFS 删除直接与传递下游；失效根键保留 tombstone，迟到的旧依赖写入返回 `ErrDependencyInvalidated`，不能复活脏缓存。
- 崩溃恢复：WAL 使用魔数、序号、长度和 CRC32 帧；重启只重放完整校验通过的前缀，尾部半写或坏帧会被截断，不会导致加载失败。
- 快照原子发布：临时快照写完并 fsync 后原子 rename，保留 `snapshot.prev` 回退；快照序号之后的 WAL 继续重放，依赖边由条目重建。
- 单目录锁：`LOCK` 上的 `flock` 防止两个进程同时写同一目录；SIGKILL 后锁由内核释放。
- 性能：查询走 map + RLock 热路径，写入复用帧缓冲并减少拷贝。默认模式面向强杀重启，不逐次 fsync；需要掉电耐久性可启用 `DurabilityFSync`。

## 使用

```go
package main

import (
    "fmt"

    "prescreen.local/ps-c34cca0193"
)

func main() {
    cache, err := compilecache.Open("/var/cache/compile")
    if err != nil {
        panic(err)
    }
    defer cache.Close()

    source := compilecache.KeyFromBytes([]byte("source-content-hash"))
    header := compilecache.KeyFromBytes([]byte("header-content-hash"))

    err = cache.PutEntry(compilecache.Entry{
        Key: source,
        Index: compilecache.Index{
            Artifact: "objects/source.o",
            Digest:   "sha256:...",
            Size:     4096,
            Data:     []byte("serialized-artifact-index"),
        },
        Dependencies: []compilecache.Key{header},
    })
    if err != nil {
        panic(err)
    }

    if entry, ok := cache.GetEntry(source); ok {
        fmt.Println(entry.Index.Artifact)
    }

    removed, err := cache.Invalidate(header)
    if err != nil {
        panic(err)
    }
    fmt.Println("removed entries:", removed)

    if err := cache.Checkpoint(); err != nil {
        panic(err)
    }
}
```

常用 API：

- `Open(dir string, opts ...Option) (*Cache, error)`
- `(*Cache).Put(key Key, index []byte, dependencies ...Key) error`
- `(*Cache).PutEntry(Entry) error`
- `(*Cache).Get(key Key) ([]byte, bool)`、`(*Cache).GetEntry(Key) (Entry, bool)`
- `(*Cache).Invalidate(root Key) (int, error)`、`InvalidateCascadeDetailed`
- `(*Cache).Delete(Key) error`
- `(*Cache).Checkpoint() error`
- `(*Cache).Validate() error`、`(*Cache).Stats() Stats`、`(*Cache).RecoveryReport() RecoveryReport`

## 验证

```bash
# 普通测试，包含真实 SIGKILL 子进程恢复
TMPDIR=/path/to/writable/tmp go test ./... -count=1

# 竞态检测
TMPDIR=/path/to/writable/tmp go test -race ./... -count=1

# 单核基准
TMPDIR=/path/to/writable/tmp go test ./... -run='^$' \
  -bench='Benchmark(GetSequential|PutUpsertSequential|InvalidateMutation)$' \
  -benchtime=1000000x -cpu=1 -benchmem
```

在本次开发环境（Linux x86_64、Intel i7-1360P、ext4、Go 1.27）固定 100 万次迭代、`-cpu=1` 的两次重复基准中，`BenchmarkGetSequential` 约 108–112 ns/op（约 890 万–930 万 ops/s），`BenchmarkPutUpsertSequential` 约 0.88–0.92 µs/op（约 109 万–114 万 ops/s），`BenchmarkInvalidateMutation` 约 0.98–1.02 µs/op（约 98 万–102 万 ops/s）。

## 需求背景

分布式编译缓存服务在多协程并发写入源文件哈希对应的编译产物索引、因头文件变更级联失效下游依赖缓存并持久化目录期间遭遇强杀时，重启常出现已失效脏缓存被错误命中、依赖边丢失或尾部损坏加载失败。本包通过 WAL、原子快照、反向依赖图、tombstone 和崩溃恢复覆盖这些问题。
