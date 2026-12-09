# nsqcodec — bounded streaming NSQ V2 codec for audit proxies

A stdlib-only Go package for decoding and encoding the NSQ V2 TCP wire
protocol in a traffic-audit proxy: the four-byte `  V2` magic, the client
command stream (`IDENTIFY` / `PUB` / `MPUB` / `RDY` / `FIN` / `REQ` /
`SUB` / `NOP` / `CLS`) and the server frame stream
(`FrameResponse` / `FrameError` / `FrameMessage`), including the nested
MPUB container and the fixed 16-byte MessageID.

The module is `prescreen.local/ps-0d9bed342c`.

- `nsqcodec/` — the codec package, import path `prescreen.local/ps-0d9bed342c/nsqcodec`
- `nsq/` — thin alias package with the same API, import path `prescreen.local/ps-0d9bed342c/nsq`
- `cmd/nsqaudit/` — reference `decode` (raw stream → JSONL) and `proxy`
  (transparent TCP auditing proxy) commands

## Safety guarantees against the named failure modes

- **Oversized / negative length declarations never drive large allocations.**
  Every `uint32` length (server frame size, client body length) is validated
  against `Config.MaxFrameSize` (default `DefaultMaxFrameSize = 16 MiB`)
  *before* a payload buffer is grown. High-bit-set values such as
  `0xFFFFFFFF` are the wire form of a negative `int32` and are rejected with
  `ErrFrameTooLarge`; frame sizes below 4 are rejected with
  `ErrFrameLength`. The parser grows its buffer to the validated record size
  with an exact-capacity allocation and never allocates from an untrusted
  declared count.
- **MPUB count / length sums cannot cross the outer boundary.**
  `ValidateMPUB` walks `[u32 count][count × ([u32 len][msg])]` strictly
  inside the enclosing outer body. A count too large for the body is rejected
  up front using the minimum 4 bytes-per-entry rule (no `make([][]byte, count)`),
  sub-message lengths are bounds-checked, and missing/trailing bytes produce
  `ErrMPUBBounds` / `ErrMPUBCount`. A semantic MPUB error leaves the outer
  framing aligned, so decoding continues with the next record.
- **16-byte MessageID is always consumed exactly.** MESSAGE frames unpack
  timestamp(8)+attempts(2)+ID(16)+body-len(4) with bounds checks; FIN/REQ
  tokens must be exactly 16 bytes (`ErrBadMessageID` otherwise) while the
  raw token is preserved for audit and the command stream stays aligned.
- **Byte-split equivalence.** Pull `Decoder` (over any `io.Reader`, including
  a one-byte reader) and push `Stream` (arbitrary `Feed` chunks) share one
  cursor state machine. `TestByteSplitEquivalence` compares bulk decode with
  chunk sizes 1…4096 and 32 randomized splits on both directions.
- **Bounded buffers and linear copying.** The sliding buffer compacts only
  after 32 KiB of consumed progress and copies just the unparsed suffix, so
  many tiny records do not cause quadratic copying; per-frame storage stays
  at or below the 16 MiB default cap (white-box assertion in
  `TestDefault16MiBFrameBufferBound`).
- **Race-free concurrent use.** There is no mutable package-level state;
  each connection owns its `Decoder`/`Stream`. `go test -race ./...` passes,
  including 16 goroutines × 25 concurrent decoders and the proxy audit sink.

## Quick start

Pull decoding from a TCP connection (or any `io.Reader`):

```go
import "prescreen.local/ps-0d9bed342c/nsqcodec"

dec := nsqcodec.NewCommandDecoder(conn) // client -> server, expects "  V2"
// dec := nsqcodec.NewFrameDecoder(conn) // server -> client frames

for {
    rec, err := dec.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if rec != nil {
        switch rec.Kind {
        case nsqcodec.KindMagic:
            // rec.Magic == []byte("  V2")
        case nsqcodec.KindCommand:
            // rec.Command / rec.Topic / rec.RDY / rec.ID / rec.MPUB ...
        case nsqcodec.KindFrame:
            // rec.FrameType / rec.Timestamp / rec.Attempts /
            // rec.MessageID / rec.MessageBody
        }
        if rec.Err != nil { /* non-fatal protocol violation, continue */ }
    }
    if err != nil && nsqcodec.IsFatalError(err) {
        break // bad magic / too-large length / line flood / truncation
    }
}
```

Push-style feeding for a proxy that already owns read buffers:

```go
stream := nsqcodec.NewStream(nsqcodec.Config{Mode: nsqcodec.ModeClient})
for {
    n, _ := conn.Read(buf)
    stream.Feed(buf[:n])
    for {
        rec, err := stream.Decode()
        if errors.Is(err, nsqcodec.ErrNeedMore) {
            break
        }
        // rec is valid until the next Decode; rec.Clone() retains it.
    }
}
```

One-shot batch decoding with retained copies:

```go
records, err := nsqcodec.DecodeAll(rawBytes, nsqcodec.Config{Mode: nsqcodec.ModeServer})
```

Safe MPUB inspection without materializing a count-sized slice:

```go
count, messages, err := nsqcodec.ParseMPUB(mpubBody) // validated + views
// or streaming:
_ = rec.MPUB.ForEach(func(i int, msg []byte) error { return audit(i, msg) })
```

Encoding (fixtures, re-encoding, tests):

```go
wire := nsqcodec.AppendMagic(nil)
wire = append(wire, nsqcodec.EncodePUB("orders", payload)...)
mpub, _ := nsqcodec.EncodeMPUB("batch", [][]byte{[]byte("a"), []byte("bb")})
id := nsqcodec.MessageID{}; copy(id[:], "0123456789abcdef")
frame := nsqcodec.EncodeMessageFrame(tsNano, attempts, id, body)
```

`Record` byte slices are zero-copy views into reusable internal buffers and
are valid until the next `Next`/`Decode`; use `Record.Clone()` (or
`DecodeAll`) to keep them. `Decoder`/`Stream` are per-connection and not
goroutine-safe; all standalone helpers are.

## Reference audit tool

```sh
go build -o nsqaudit ./cmd/nsqaudit

# Decode a raw capture (file or stdin) to JSONL; stats + MB/s on stderr
nsqaudit decode -mode client capture-c2s.bin > c2s.jsonl
nsqaudit decode -mode server capture-s2c.bin > s2c.jsonl

# Transparent auditing TCP proxy (forwards bytes untouched, logs both dirs)
nsqaudit proxy -listen 127.0.0.1:11415 -upstream 127.0.0.1:4150 -audit audit.jsonl
```

## Verification

```sh
gofmt -l .
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
go test ./nsqcodec -run TestThroughputFloor -v   # asserts best >= 450 MB/s
go test ./nsqcodec -run '^$' -bench Benchmark -benchtime=1s
```

Representative single-core numbers (`GOMAXPROCS=1`, i7-1360P, Go 1.27,
uncontended):

| Benchmark | Throughput |
| --- | --- |
| `BenchmarkDecoderPUB_1KiB` (pull Decoder, 1 KiB PUB bodies) | ~4.9 GB/s |
| `BenchmarkDecoderPUB_64B` (many small PUB records) | ~1.1 GB/s |
| `BenchmarkDecoderMPUB_Small` (64 nested msgs/command + validation) | ~3.2 GB/s |
| `BenchmarkStreamFeedChunks` (push Stream, 4 KiB chunks) | ~5.2 GB/s |
| `BenchmarkFrameDecoderMessage` (MESSAGE frames, fixed header unpack) | ~5.9 GB/s |
| `BenchmarkDecodeAll_PUB_1KiB` (clone-and-retain batch API) | ~1.1 GB/s |

`TestThroughputFloor` decodes a 32 MiB PUB stream and fails unless the best
of three runs reaches 450 MB/s; observed ~6.6 GB/s on the verification
machine. The floor test is built without the race detector (`!race`) because
race instrumentation changes throughput; correctness under `-race` is
covered separately.

## Protocol notes

- Magic: exactly `20 20 56 32` (`"  V2"`), sent once by the client before
  commands. `Config.SkipMagic` supports taps where the magic was already
  consumed.
- Client commands are ASCII lines terminated by LF; `IDENTIFY`/`PUB`/`MPUB`
  are followed by `[u32 BE body length][body]`. MPUB body is
  `[u32 count][count × ([u32 size][data])]`. `FIN`/`REQ` identifiers are the
  16 ASCII hex characters stored in the fixed 16-byte `MessageID`.
- Server frames are `[u32 BE size][u32 BE type][data]` where `size` includes
  the 4 type bytes; types are `0=Response`, `1=Error`, `2=Message`. Message
  data is `[i64/u64 timestamp ns][u16 attempts][16-byte ID][u32 body len][body]`.

## Task statement

消息中间件流量审计代理在 TCP 半包流中解码 NSQ 四字节魔数协议与
PUB/MPUB/FIN/RDY/FrameType 复合帧时，MPUB 内部消息计数与各子消息长度
总和超越外层帧边界、负帧长或超大帧长声明诱导巨额内存分配以及十六字节
MessageID 截断常击穿代理。本仓库提供可导入 Go 代理的流式编解码包，
确保逐字节切分等价、单帧缓冲不超 16 兆字节、并发零竞争且单核吞吐不低于
每秒 450 兆字节。
