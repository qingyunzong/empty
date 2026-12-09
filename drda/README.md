# DRDA Streaming Codec Verification

Package `drda` implements a dependency-free Go codec and structural verifier for DRDA DSS streams containing DDM objects.

Import path:

```go
import drda "prescreen.local/ps-fb9725c594/drda"
```

The module root path `prescreen.local/ps-fb9725c594` also exposes the same API through a root `drda` package facade.

## One-shot Verification

```go
frames, err := drda.ParseStream(rawBytes)
if err != nil {
    var syntaxErr *drda.ProtocolError
    if errors.As(err, &syntaxErr) {
        // syntaxErr.Code is the SYNERRCD-compatible code.
    }
    return err
}

roundTrip, err := drda.EncodeFrames(frames)
// bytes.Equal(roundTrip, rawBytes) for valid input.
```

## TCP Stream

```go
decoder := drda.NewDecoder(conn) // conn satisfies io.Reader
for {
    frame, err := decoder.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        return err
    }
    // frame.CorrelationID, frame.Flags, frame.Type, frame.Objects
}
```

`Decoder.Next` uses `io.ReadFull`, so results do not depend on TCP read segmentation.

## Push-style Chunk Parser

```go
parser := drda.NewStreamParser()
frames, err := parser.Feed(tcpChunk)
if err != nil {
    // A structured protocol error; the outer DSS boundary is still known.
}
if err := parser.Finish(); err != nil {
    return err
}
```

## Wire Rules

- DSSHDR: `LL uint16` (total DSS length including header), `Magic=0xD0`, `DSSFMT byte`, `RC uint16`.
- Format flags: `0x80` reserved, `0x40` Chained, `0x20` Continue/error continuation, `0x10` Same Correlation; low nibble is DSS type.
- `Same Correlation` and `Continue` require `Chained` in the same format byte.
- A Continue frame without an open chain, or a Chained frame at end of stream, returns a structured chain error.
- Same-correlation hints are checked against the next correlation ID.
- Standard DDM `LL` includes `LL` and `CP`; minimum valid value is 4. The complete object must stay inside the DSS payload.
- Extended DDM form supported by this package: `FF FF` marker, `uint32` total length, `CP uint16`. It is validated against the outer DSS boundary and never drives an unchecked allocation.

## Checks

```sh
go test ./drda -count=1
go test -race ./... -count=1
go test ./drda -run '^$' -fuzz=FuzzParseNoPanic -fuzztime=20s
```
