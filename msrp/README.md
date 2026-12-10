# msrp

`msrp` is a dependency-free Go streaming codec for RFC 4975 MSRP frames and
chunk reassembly.

## Usage

```go
decoder := msrp.NewDecoder(msrp.DefaultLimits())
frames, err := decoder.Feed(tcpSegment)
```

`Feed` can be called with any byte boundaries, including one byte at a time.
It keeps parser state between calls and returns each complete frame once.

For message reassembly:

```go
session := msrp.NewSession(msrp.DefaultLimits())
events, err := session.Feed(tcpSegment)
```

## Safety properties

- Bodies are length-driven by `Byte-Range`; content containing `-------` is
  never treated as an end marker.
- The seven-hyphen sentinel, transaction ID and `$`, `#` or `+` flag are
  validated only after the declared body length is consumed.
- Wildcard, reversed, out-of-bounds, gap and overlapping ranges are rejected.
- Reassembly requires every chunk of a message to use the same transaction ID.
- The default session ceiling is 16 MiB and no goroutines or package-global
  mutable state are used.

Encoding is available through `MarshalFrame`, `WriteFrame` and `ChunkWriter`.
