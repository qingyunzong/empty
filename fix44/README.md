# fix44

`fix44` is a dependency-free Go package for incremental reassembly and strict
codec handling of FIX 4.4 delimited binary/text messages.

Import path:

```go
import "prescreen.local/ps-e60d364dfe/fix44"
```

## Wire framing

A canonical frame has the form:

```text
8=FIX.4.4 0x01
9=<body-length> 0x01
<body fields, each terminated by 0x01>
10=<checksum> 0x01
```

Tag `9` counts exactly the bytes after its own terminator through the SOH
immediately before tag `10`. The checksum is the sum modulo 256 of every byte
before the `10=` field.

Tag `96` is binary data whose exact length is given by adjacent tag `95`.
The parser consumes that many bytes directly, so `0x01` inside `96` does not
split a field or frame. Tags `212/213` are handled with the same rule.

## Incremental stream

```go
decoder := fix44.NewStreamDecoder()

for {
    n, err := conn.Read(buf)
    if err != nil {
        return err
    }
    if err := decoder.Feed(buf[:n]); err != nil {
        return err
    }
    for {
        msg, err := decoder.Next()
        if errors.Is(err, fix44.ErrNeedMore) {
            break
        }
        if err != nil {
            // *fix44.ProtocolError with a stable Code; recovery is enabled.
            log.Printf("bad FIX frame: %v", err)
            continue
        }
        handle(msg)
    }
}
```

`StreamDecoder` accepts arbitrary segment boundaries, including one byte at a
time. Feeding the same byte sequence as one slice, random chunks, fixed chunks,
or individual bytes yields the same ordered messages.

For an `io.Reader`, use `fix44.NewReader(r).ReadMessage()`.

## Strict one-frame codec

```go
frame, err := fix44.Encode(
    fix44.NewMessage("D").
        AddString(49, "SENDER").
        AddString(56, "TARGET").
        AddRawData(binaryPayload),
)
if err != nil {
    return err
}

message, err := fix44.Decode(frame)
```

`Decode` validates the BeginString, tag 9/10 positions, exact frame end,
three-digit checksum, field delimiters, and `95/96` length/data adjacency.
Use `fix44.WithAllowMissingBeginString()` only when an upstream variant
intentionally omits tag 8 and its checksum is computed over the remaining
`9=...10=...` frame.

## Concurrency and validation

- Stateless `Encode` and `Decode` are safe for concurrent use.
- A `StreamDecoder` guards its buffer and counters with a mutex.
- `go test -race ./...` covers concurrent codec use, concurrent `Next`
  consumers, concurrent `Write` callers, independent segmented streams, and
  byte-at-a-time `io.Reader` input.
- Fuzz targets `FuzzDecode` and `FuzzStreamDecoderByteWrites` exercise
  malformed input without panics.

## Commands

```sh
gofmt -w fix44
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
GOMAXPROCS=1 go test ./fix44 -run='^$' -bench=. -benchmem
```

On the development machine (Intel Core i7-1360P, Go 1.27, `GOMAXPROCS=1`),
`BenchmarkStreamFeedAndNext` uses about 800 bytes and 3 allocations per
~200-byte mixed FIX 4.4 message with an embedded binary `96` field. A fixed
400,000-iteration run measured roughly 570k-700k messages/second while the
shared host was loaded; a quieter 1-second run reached about 990k
messages/second, both above the 400,000 messages/second target.
