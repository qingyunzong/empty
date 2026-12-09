# uWSGI binary stream codec

`uwsgi` is a dependency-free Go package for incrementally decoding and encoding uWSGI binary frames on reused proxy connections.

## Frame format

Each frame begins with a four-byte header:

- `modifier1`: one byte
- `data size`: two bytes, little-endian
- `modifier2`: one byte

For `modifier1 == 0`, the payload starts with a little-endian u16 dictionary size followed by u16-prefixed key/value pairs. Bytes after the dictionary are exposed as the original HTTP request body. For every other `modifier1`, the complete payload is exposed as an opaque raw body.

## Streaming use

`Decoder.Feed` returns the number of bytes consumed, a frame when one is complete, and an error. Unconsumed bytes belong to the next frame and stay under caller control. Call `Reset` after handling a frame or sticky parse error before decoding the next frame.

```go
import uwsgicodec "prescreen.local/ps-c375acffa5/uwsgi"

decoder := uwsgicodec.NewDecoder()

for {
    n, frame, err := decoder.Feed(buf)
    buf = buf[n:]
    if err != nil {
        // ParseError.Offset is relative to the start of this frame.
        decoder.Reset()
        continue
    }
    if frame != nil {
        handle(frame)
        decoder.Reset()
    }
    if len(buf) == 0 {
        break
    }
}
```

Use `Decode` for a complete single packet, `Marshal` to allocate a new encoded frame, or `AppendFrame` to append into an existing buffer.

## Guarantees

- Any incremental byte split produces the same frame and parse-error offset as one-shot `Decode`.
- A `Decoder` holds no global state; use one decoder per stream, and independent decoders are safe for concurrent goroutines.
- The protocol's u16 payload size limits retained frame data to 65,535 bytes; decoder header storage adds at most three bytes, below the four MiB working-memory limit.
- Malformed dictionary sizes, length declarations crossing the dictionary tail, and non-zero `modifier1` raw-body boundaries are checked without reading beyond the declared payload.

Run checks with:

```sh
go test ./...
go test -race ./...
go test -run '^$' -bench BenchmarkDecode -benchmem ./uwsgi
```
