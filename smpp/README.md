# SMPP v3.4/v5.0 streaming codec

`smpp` is a dependency-free Go package for framing and strict decoding of SMPP
binary PDUs over TCP. It supports the common v3.4/v5.0 header and the shared
`submit_sm` (`0x00000004`) and `deliver_sm` (`0x00000005`) mandatory layouts,
including Optional TLVs and the `message_payload` (`0x0424`) cross-field rule.

Import path:

```go
import "prescreen.local/ps-5199108a7a/smpp"
```

## TCP gateway usage

```go
decoder := smpp.NewDecoder(conn)
encoder := smpp.NewWriter(conn)

for {
    pdu, err := decoder.ReadPDU()
    if errors.Is(err, io.EOF) {
        return nil
    }
    if err != nil {
        return err // Invalid framing should close the connection.
    }

    switch pdu.CommandID {
    case smpp.CommandSubmitSM, smpp.CommandDeliverSM:
        msg := pdu.Message
        _ = msg.SourceAddress
        _ = msg.ShortMessage
        _ = msg.TLVs
    }

    response := &smpp.PDU{
        Header: smpp.Header{
            CommandID:      pdu.CommandID + 0x80000000,
            CommandStatus:  0,
            SequenceNumber: pdu.SequenceNumber,
        },
        Body: []byte{}, // Build the command-specific response body/TLVs.
    }
    if err := encoder.WritePDU(response); err != nil {
        return err
    }
}
```

For raw TCP read chunks that are already available as `[]byte`, use
`IncrementalDecoder.Push`. It accepts arbitrary segmentation, retains only an
incomplete prefix, copies emitted frames, and returns all complete PDUs:

```go
decoder := smpp.NewIncrementalDecoder()
pdus, err := decoder.Push(readBuffer[:n])
if err != nil {
    return err
}
for _, pdu := range pdus {
    // ...
}
```

A complete in-memory frame can also be decoded with the stateless,
goroutine-safe `smpp.DecodePDU(frame)`.

## Validation limits

- `command_length < 16` is rejected before body allocation.
- `command_length > 4 MiB` is rejected; decoder frame allocations are bounded
  by `smpp.MaxFrameSize`.
- C-Octet strings require NUL termination and enforce wire limits including the
  NUL: `service_type` 6, addresses 21, date/time fields 17.
- `sm_length` is restricted to 0..254 and must fit before the TLV region.
- TLV tags/lengths are bounds-checked against the remaining PDU.
- When `message_payload` is present, SMPP requires `sm_length == 0`; a
  non-empty `short_message` combined with that TLV is rejected.

`Decoder` and `IncrementalDecoder` represent one stream and should be used by
one connection goroutine. `DecodePDU`, `EncodePDU`, and `EncodeMessage` have
no mutable package state and are safe for concurrent use. `Writer` serializes
concurrent writes with a mutex.

## Verification

```sh
go test ./smpp -count=1
go test -race ./...
GOMAXPROCS=1 go test ./smpp -run '^$' -bench=. -benchtime=1s -benchmem
```

Measured on a Linux amd64 host with Go 1.27 and `GOMAXPROCS=1` for the
representative 82-byte SubmitSM fixture:

| Path | Result | Approximate throughput |
| --- | ---: | ---: |
| `DecodePDU` SubmitSM | 323.5 ns/op, 6 allocs | 3.09M frames/s |
| `Decoder.ReadPDU` over a repeating reader | 390.1 ns/op, 8 allocs | 2.56M frames/s |
| `Decoder.ReadPDU` with one-byte reads | 656.5 ns/op | 1.52M frames/s |
| `IncrementalDecoder.Push` one byte at a time | 2103 ns/frame, 14 allocs | 475K frames/s |

All measured streaming paths exceed the required 350,000 frames/s single-core
target on the benchmark host.
