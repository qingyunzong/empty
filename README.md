冷备导入器流式读取 Redis RDB 快照时，REDIS 魔数后 rdb_version 不可识别、length encoding 声明的 string 或 ziplist 基数冲出剩余字节、expire 辅助码与后续 value_type 错位，再叠加文件中途截断，现有读取器常越界或把后续键值粘连解码。需要可导入的 Go 流式编解码包：畸形与截断明确拒绝且进程不崩溃；整文件、随机切片与逐字节推进得到相同键值事件；多快照并发解析无共享可变状态；单流峰值内存不超过 512 千字节；畸形语料与基准确认单核每秒至少处理 9 万个对象事件。

## 使用

```go
import rdb "prescreen.local/ps-ae0e33b830"

f, err := os.Open("dump.rdb")
if err != nil {
	return err
}
defer f.Close()

// Scan 只回调键值对象；AUX/SELECTDB/RESIZEDB 等元数据事件会被跳过。
err = rdb.Scan(f, func(e rdb.Entry) error {
	// e.Key / e.Value 是二进制安全的 []byte；e.DB、e.Type、
	// e.ExpireAtMs、e.Values、e.Hash、e.ZSet 描述完整对象。
	return nil
})
```

需要观察完整事件流时使用 `NewDecoder`：

```go
d := rdb.NewDecoder(r)
for {
	ev, err := d.Next()
	if errors.Is(err, io.EOF) {
		break
	}
	if err != nil {
		return err
	}
	switch ev.Kind {
	case rdb.EventHeader:
		fmt.Println("version", ev.Version)
	case rdb.EventKeyValue:
		use(ev.Entry)
	}
}
```

`Next` 返回头、AUX、SELECTDB、RESIZEDB、键值和结束事件；`NextEntry`
只返回键值对象。`DecodeAll` 仅适合小快照，因为它会保留全部结果。

## 保证

- **严格拒绝畸形输入**：校验 `REDIS` 魔数、四位十进制版本号（支持 1..12）、
  全部 length encoding、集合基数、ziplist/listpack/intset/zipmap 内部结构、
  过期时间与下一个 value type 的配对关系、末尾 CRC64。
- **截断不越界**：每次读取都要求精确字节数；已声明长度在分配前与可用的
  剩余字节比较。所有错误都是 `ParseError`，可用 `errors.Is` 匹配
  `ErrTruncated`、`ErrMalformedLength`、`ErrDanglingMetadata`、
  `ErrMalformedEncoding`、`ErrChecksum` 等哨兵错误。`Next` 还有 panic
  隔离，畸形输入不会击穿进程。
- **分片无关**：解码器只依赖 `io.Reader`，不要求一次读满。整文件、
  随机大小切片和 `iotest.OneByteReader` 会产生逐字段相同的 `Event` 序列。
- **并发独立**：每个 `Decoder` 有自己的缓冲区和状态；包级只有只读 CRC
  查找表。同一个 Decoder 不应并发调用，不同快照可任意并发。
- **有界内存**：默认输入缓冲 32 KiB、单对象预算 256 KiB、单字符串
  192 KiB、单集合 4096 项。可通过 `WithBufferSize`、
  `WithMaxStringBytes`、`WithMaxObjectBytes`、
  `WithMaxCollectionEntries` 调整；超限返回 `ErrLimit`，不会先分配再失败。
- **流式性能**：CRC64 使用切片查表，普通字符串对象解析无共享锁、无非必要
  全文件缓存。`go test -bench BenchmarkDecodeObjects` 在当前测试机上为
  每秒数百万个对象事件（远高于 9 万/秒门槛，`TestThroughputFloor` 也会
  直接检查该下限）。

## 支持的对象

字符串（含 int8/int16/int32/LZF）、list/set/hash/zset、`ZSET_2`、旧式
ASCII double zset、ziplist、listpack、intset、zipmap、quicklist/
quicklist2 和 stream listpack 元数据结构。模块对象、集群 slot 元数据以及
Redis 7.4 的 hash field-expiration 类型会以 `ErrUnsupportedType` 明确拒绝，
不会误当成普通字符串继续解码。

## 限制与安全边界

默认限制是为了满足单流 512 KiB 峰值内存的要求。若导入的合法快照包含更大
的单个字符串或集合，可以显式提高对应 Option，但内存上界也会随之上调。
`DecodeAll` 的返回切片本身不计入流式内存上界，生产导入应使用 `Scan` 或
`NextEntry`。
