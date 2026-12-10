# OpenVPN TCP Stream Codec and Replay Checker

`package openvpn` is a standard-library-only Go implementation for the
TCP-framed OpenVPN wire layouts described in the audit gateway task.

Import path:

```go
import "prescreen.local/ps-bc2ef4ac07/openvpn"
```

## Wire layout

TCP records use a big-endian uint16 length prefix followed by the inner
OpenVPN frame. The decoder never assumes that one `Read` or TCP chunk contains
a complete length header or frame body.

Inner first byte:

- `opcode = first[0] >> 3`
- `key_id = first[0] & 0x07`

Known opcodes are exposed as `OpPDataV1`, `OpPControlHardResetClientV2`,
`OpPControlHardResetServerV2`, `OpPControlSoftResetV1`, `OpPControlV1`,
`OpPAckV1`, and `OpPDataV2`.

Control and ACK frames are parsed in this exact order:

1. eight-byte `SessionID`;
2. uint8 `packet_id_array_len`;
3. that many big-endian uint32 ACK packet IDs;
4. eight-byte `RemoteSessionID`, only when the ACK array is non-empty;
5. for control frames, uint32 `ControlPacketID`;
6. remaining bytes as `Payload`.

`P_DATA_V2` skips the three-byte big-endian Peer-ID after the first byte;
`P_DATA_V1` treats all bytes after the first as payload.

## Streaming decode

Use `Decoder` for an `io.Reader`, including a live TCP connection or a
chunked test reader:

```go
decoder := openvpn.NewDecoder(conn)
for {
    frame, err := decoder.Next()
    if errors.Is(err, io.EOF) {
        return
    }
    if err != nil {
        return err
    }
    _ = frame.Opcode
    _ = frame.SessionID
    _ = frame.AckIDs
    _ = frame.ControlPacketID
    _ = frame.Payload
}
```

For a gateway read loop that already has TCP chunks, use `StreamParser.Feed`:

```go
parser := openvpn.NewStreamParser()
err := parser.Feed(chunk, func(frame *openvpn.Frame) error {
    return audit(frame)
})
```

`DecodeInto` reuses one `Frame` and its ACK backing array for high-throughput
pipelines. The returned frame is overwritten by the next `DecodeInto` call, so
process it immediately or copy the fields needed later.

## Encoding

`EncodeFrame` returns a complete TCP record with the two-byte length prefix.
`Encoder.Encode` writes one record to an `io.Writer`. `AppendTCPFrame` and
`AppendTCPBytes` support buffer reuse.

## Concurrent replay protection

`ReplayChecker` is safe for concurrent use and keeps one 64-slot bitmap per
`SessionKey{ConnectionID, SessionID}`. The window accepts a new maximum,
tracks out-of-order sequences inside the last 64 values, reports
`ErrReplay` for duplicates, and reports `ErrSequenceTooOld` for sequences
outside the window.

```go
checker := openvpn.NewReplayChecker(openvpn.WithMaxSessions(4096))
key := openvpn.SessionKey{
    ConnectionID: connectionID,
    SessionID:    frame.SessionID,
}
if err := checker.Check(key, uint64(frame.ControlPacketID)); err != nil {
    // duplicate or stale sequence
}
```

The default session table is LRU-bounded at 1024 keys. `Reset` removes one
session and `ResetConnection` removes all sessions for one TCP connection.
`Auditor.Observe` automatically clears the connection window when either Hard
Reset opcode is seen and then checks the visible control sequence.

`P_DATA_V1` and `P_DATA_V2` payloads are opaque at this framing layer because
their data packet IDs are inside the protected data payload. After an optional
bypass decryption/extraction step, call `ReplayChecker.Check` or
`Auditor.CheckSequence` with the recovered uint64 sequence.

## Verification

```sh
gofmt -w openvpn
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
go test ./openvpn -run '^TestParseReplayBudget100K$' -v
go test ./openvpn -run='^$' -bench='BenchmarkParseReplay100K' -benchmem
```

The budget test builds 100,000 complex control frames, each with one ACK ID,
remote session ID, control sequence, and payload, then parses and checks all
of them. It asserts a best-of-five elapsed time below 80 ms in a normal
non-race build. The race build runs all correctness and concurrency tests; the
timing assertion is skipped there because race instrumentation changes the
performance characteristic.
