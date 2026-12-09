# spicestream

`spicestream` is a dependency-free Go streaming codec for the SPICE channel
frames used by a cloud-desktop transport proxy:

- `SpiceDataHeader`: packed little-endian full header, 18 bytes
  (`serial uint64`, `type uint16`, `size uint32`, `sub_list uint32`).
- `SpiceMiniDataHeader`: packed little-endian compact header, 6 bytes
  (`type uint16`, `size uint32`).
- `SpiceSubMessageList`: `count uint16` followed by `count` little-endian
  `uint32` offsets. Offsets are relative to the first byte after
  `SpiceDataHeader`.

The package reassembles TCP segments through `io.ReadFull` and a bounded
buffered reader. The declared body length is checked against a hard 16 MiB
limit before allocation. Sub-list count, offset table, sub-message headers,
sub-message bodies, aliasing and overlapping ranges are validated before a
frame is returned.

## Install

The module is already part of `prescreen.local/ps-cc6a3daa3c`:

```go
import "prescreen.local/ps-cc6a3daa3c/spicestream"
```

## Read a negotiated mini-header channel

```go
reader := spicestream.NewMiniReader(conn,
    spicestream.WithChannel(spicestream.ChannelDisplay,
        spicestream.DirectionServerToClient),
)

for {
    frame, err := reader.ReadFrame()
    if errors.Is(err, io.EOF) {
        return
    }
    if err != nil {
        // A protocol/limit error means the ordered stream cannot be safely
        // resynchronized; close the SPICE channel connection.
        _ = conn.Close()
        return err
    }

    // frame.Body is the complete bytes following the 6-byte mini header.
    // Forward frame.Body together with frame.Type according to the proxy policy.
    _ = frame.Type
    _ = frame.Body
}
```

For a legacy full-header channel use `spicestream.NewFullReader`. Full frames
with `SubListOffset != 0` expose `frame.SubList`; `frame.MainBody()` returns the
main-message region before the sub-list location.

## Encode and forward

```go
encoded, err := spicestream.EncodeFrame(spicestream.Frame{
    Header: spicestream.Header{
        Format: spicestream.FormatMini,
        Type:   101,
        Size:   uint32(len(payload)),
    },
    Body: payload,
})
if err != nil {
    return err
}
_, err = upstream.Write(encoded)
```

`spicestream.Writer` serializes frames to an `io.Writer` and serializes writes
with a mutex. `AppendFrame`, `AppendMiniHeader` and `AppendFullHeader` support
buffer-pooled hot paths.

## Policy

`WithChannel` supplies the channel type learned during the SPICE link/channel
handshake; the data header itself does not contain the channel type. The
default validator rejects zero codes, unknown channel IDs and code ranges that
do not belong to the built-in SPICE channel families. Proxies with a complete
handler table can supply `spicestream.WithMessageValidator(...)` or
`spicestream.MessageValidatorFunc`.

A `Reader` serializes `ReadFrame` calls with an internal mutex and is safe for
concurrent callers, though one ordered TCP stream normally has one reader
goroutine. Separate readers and package-level encode/decode functions are safe
for concurrent use.

## Verification

```sh
go test ./...
go test -race ./...
go test ./spicestream -bench 'BenchmarkReader(Mini|Full)Small' -benchtime=1s
go run ./cmd/spicebench -frames=350000 -payload=32 -format=mini -channel=display
```

The checked-in throughput test decodes 350,000 small mini frames and fails if
the measured single-goroutine rate is below 350,000 frames/s. The benchmark
command sets `GOMAXPROCS=1` and exits non-zero when its default 350,000 fps
floor is not met.
