# RFC 5444 Go codec

Pure standard-library Go implementation of RFC 5444 section 5.

## Import

```go
import "prescreen.local/ps-bab6ad174c/rfc5444"
```

A root-level alias package with the same API is also available at
`prescreen.local/ps-bab6ad174c`.

## Example

```go
addresses := [][]byte{
    {192, 168, 1, 10},
    {192, 168, 1, 20},
}
block, err := rfc5444.NewAddressBlock(addresses, []int{24})
if err != nil {
    panic(err)
}
block.TLVs = []rfc5444.TLV{{
    Type:       10,
    IndexMode:  rfc5444.IndexSingle,
    IndexStart: 1,
    HasValue:   true,
    Value:      []byte{0x7e},
}}

message := &rfc5444.Message{
    Type:          1,
    AddressLength: rfc5444.IPv4AddressLength,
    AddressBlocks: []*rfc5444.AddressBlock{block},
}
packet := &rfc5444.Packet{Messages: []*rfc5444.Message{message}}
wire, err := packet.Encode()
if err != nil {
    panic(err)
}

decoded, err := rfc5444.DecodePacket(wire)
if err != nil {
    panic(err)
}
_ = decoded
```

## Validation

The decoder rejects truncated frames, unsupported versions, invalid flag
combinations, `num-addr == 0`, impossible head/tail partitions, invalid
prefix lengths, out-of-range TLV indexes, indivisible multi-value lengths,
and overlapping intervals for TLVs with the same full type in one Address
Block TLV block.

Run the tests with:

```sh
go test ./... -count=1
go vet ./...
```
