# SMB2/SMB3 frame codec

The package `prescreen.local/ps-8bc8cad332/smb2/smb2` provides an importable,
allocation-conscious codec for gateway pre-screening.

## Capabilities

- Single and compound SMB2 command encode/decode with aligned `NextCommand`.
- Negotiate, Session Setup, and Create request/response field parsing.
- Bounded `SMB2_NEGOTIATE_CONTEXT` and `SMB2_CREATE_CONTEXT` validation.
- Session status mapping through `Command.SessionState`.
- Chained and unchained SMB2 compression transform header validation.
- Explicit error returns for truncation, overflow, backward links, circular
  links, unaligned links, and malformed contexts.

## Usage

```go
frame, err := smb2.DecodeFrame(packet)
if err != nil {
    return err
}

buf := make([]byte, 0, len(packet))
encoded, err := smb2.MarshalFrame(frame, buf)
if err != nil {
    return err
}
```

Decoded byte fields alias the input packet. Reuse or release the packet only
after the decoded frame is no longer needed. Pass a reusable buffer to
`MarshalFrame` or `MarshalCompressionTransform` to avoid hot-path allocation.

## Verification

```sh
go test ./...
go test -race ./...
go test ./smb2 -run '^$' -fuzz=FuzzDecodeFrame -fuzztime=10s
GOMAXPROCS=1 go test ./smb2 -bench=BenchmarkCompoundRoundTrip -benchmem -run '^$'
```
