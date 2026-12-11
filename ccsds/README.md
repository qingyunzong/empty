# CCSDS 133.0-B Space Packet streaming codec and reassembler

Package `ccsds` is an importable Go implementation of the CCSDS Space Packet
primary-header format, strict stream decoding/encoding, and APID-keyed
segment reassembly. It uses only the Go standard library and has no mutable
package-level state.

Import path:

```go
import "prescreen.local/ps-1e74f9fd1f/ccsds"
```

## Raw streaming decode

```go
decoder := ccsds.NewDecoder(downlinkReader)
for {
    packet, err := decoder.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        // *ccsds.ProtocolError wraps ccsds.ErrBadVersion, ErrTruncated,
        // ErrSecondaryHeaderConflict, ErrBadLength, etc.
        return err
    }
    _ = packet.APID
    _ = packet.Flags
    _ = packet.SequenceCount
    process(packet.Data)
}
```

`Decoder` reads through `io.Reader`, so a whole buffer, arbitrary chunk
sizes, and one-byte reads all follow the same framing path. The tests compare
the complete decoded sequence for chunk sizes `1, 2, 3, 5, 6, 7, 13, 64, 1024`
and a whole block.

## Encoding

```go
packet, err := ccsds.NewPacket(
    42,
    ccsds.FlagsUnsegmented,
    1234,
    []byte("payload"),
)
if err != nil {
    return err
}

encoder := ccsds.NewEncoder(outputWriter)
if err := encoder.Encode(packet); err != nil {
    return err
}
```

For segmented data, create packets with `FlagsFirst`, zero or more
`FlagsContinuation`, and `FlagsLast`. Every packet's `PacketDataLength` is the
data-field length minus one; `Packet` validation rejects inconsistent Go slice
lengths.

## Reassembly

```go
stream := ccsds.NewStream(downlinkReader)
for {
    message, err := stream.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        // The offending APID partial transfer is discarded; the stream remains
        // usable for later packets.
        return err
    }
    writeReassembled(message.APID, message.SegmentCount, message.Data)
}
```

`Reassembler`/`Stream` maintains separate state for interleaved APIDs and
enforces these transitions:

- idle accepts `FlagsFirst` or `FlagsUnsegmented`;
- after `First`, only `Continuation` or `Last` is accepted;
- after `Continuation`, only `Continuation` or `Last` is accepted;
- `Last` completes the message and returns to idle.

The 14-bit sequence count is compared modulo 16384. Adjacent duplicate counts
are rejected, a modular distance greater than one reports missing counts and
aborts the affected transfer, and wrap from `16383` to `0` is accepted.
Immutable header identity fields (`Version`, `PacketType`,
`SecondaryHeader`, `APID`) must match across one segmented transfer.

CCSDS does not encode a secondary-header length in the six-byte primary
header. Use `Config.MinSecondaryHeaderLength` and/or
`Config.SecondaryHeaderMinLength` to enforce a mission-specific conflict rule
when `SecondaryHeaderFlag` is set. The default minimum is one data octet,
which is also the protocol minimum implied by `PDL >= 0`.

## Bounded memory and concurrency

Default resource limits are:

- wire data field: at most `65536` octets (CCSDS hard maximum);
- one reassembled message: at most `32 KiB`;
- copied payload retained across open APID transfers: at most `48 KiB`;
- concurrently open APID state machines: at most `32`.

The default reassembly append/copy payload peak is bounded by
`MaxPendingBytes + MaxMessageSize` (`80 KiB`); a protocol-maximum raw frame is
`64 KiB`, and the default pending budget leaves headroom for bounded
header/map metadata below the `128 KiB` stream budget. Sequence history has at
most the 2048 possible APID keys. Configure
larger limits explicitly only when the receiver profile requires them.

One `Decoder`, `Encoder`, `Reassembler`, or `Stream` must be used by one
goroutine at a time. For concurrent receive channels, create an independent
stream per goroutine. The package has no mutable global state;
`go test -race ./...` and `TestConcurrentIndependentStreamsRaceFree` cover
16 goroutines with repeated interleaved streams.

## Verification

```sh
go test ./...
go test -race ./...
go vet ./...
go test ./ccsds -bench=BenchmarkDecoderSmallPacket -benchtime=2s -cpu=1
go test ./ccsds -fuzz=FuzzDecoderNoPanic -fuzztime=30s
```

On the development machine, a one-CPU mixed 15-packet block benchmark reported
about 6.56 million packets/s; the small-packet microbenchmark is approximately
0.18–0.50 µs/op depending on run variance. Both are well above the 350,000
packets/s target.
