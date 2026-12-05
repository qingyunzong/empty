package rfc5444_test

import (
	"errors"
	"testing"

	"prescreen.local/ps-bab6ad174c/rfc5444"
)

const validMinimalPacketHex = "000103000e000001000a0000010000"

func TestHandCraftedMinimalPacket(t *testing.T) {
	packet, err := rfc5444.DecodePacket(mustHex(t, validMinimalPacketHex))
	if err != nil {
		t.Fatal(err)
	}
	if len(packet.Messages) != 1 {
		t.Fatalf("messages=%d want 1", len(packet.Messages))
	}
	message := packet.Messages[0]
	if message.Type != 1 || message.AddressLength != 4 || message.Size != 14 {
		t.Fatalf("unexpected message header: type=%d addrLen=%d size=%d", message.Type, message.AddressLength, message.Size)
	}
	if len(message.TLVs) != 0 || len(message.AddressBlocks) != 1 {
		t.Fatalf("unexpected blocks: messageTLVs=%d addressBlocks=%d", len(message.TLVs), len(message.AddressBlocks))
	}
	block := message.AddressBlocks[0]
	if len(block.Objects) != 1 || len(block.TLVs) != 0 {
		t.Fatalf("unexpected address block: objects=%d tlvs=%d", len(block.Objects), len(block.TLVs))
	}
	requireEqualBytes(t, block.Objects[0].Address, mustIPv4(t, "10.0.0.1"), "minimal packet address")
	reencoded, err := packet.Encode()
	if err != nil {
		t.Fatal(err)
	}
	requireEqualBytes(t, reencoded, mustHex(t, validMinimalPacketHex), "canonical re-encode of handcrafted packet")
}

func TestDecodePacketRejectsMalformedFrames(t *testing.T) {
	valid := mustHex(t, validMinimalPacketHex)
	withMutation := func(mutate func([]byte)) []byte {
		data := append([]byte(nil), valid...)
		mutate(data)
		return data
	}

	cases := []struct {
		name string
		data []byte
		want error
	}{
		{name: "empty packet", data: []byte{}, want: rfc5444.ErrTruncated},
		{name: "bad version nibble", data: withMutation(func(b []byte) { b[0] = 0x10 }), want: rfc5444.ErrInvalidVersion},
		{name: "truncated packet sequence", data: []byte{0x08}, want: rfc5444.ErrTruncated},
		{name: "packet TLV length overflow", data: mustHex(t, "04ffff"), want: rfc5444.ErrTruncated},
		{name: "packet TLV flag conflict", data: mustHex(t, "0400020160"), want: rfc5444.ErrInvalidFlags},
		{name: "message size below header", data: withMutation(func(b []byte) { b[3] = 0x00; b[4] = 0x03 }), want: rfc5444.ErrInvalidMessageSize},
		{name: "message size beyond packet", data: withMutation(func(b []byte) { b[3] = 0xff; b[4] = 0xff }), want: rfc5444.ErrInvalidMessageSize},
		{name: "truncated message header", data: []byte{0x00, 0x01, 0x03}, want: rfc5444.ErrTruncated},
		{name: "truncated message body", data: valid[:12], want: rfc5444.ErrInvalidMessageSize},
		{name: "zero num-addr", data: withMutation(func(b []byte) { b[7] = 0x00 }), want: rfc5444.ErrInvalidAddress},
		{name: "full and zero tail conflict", data: withMutation(func(b []byte) { b[8] = 0x60 }), want: rfc5444.ErrInvalidFlags},
		{name: "single and multiple prefix conflict", data: withMutation(func(b []byte) { b[8] = 0x18 }), want: rfc5444.ErrInvalidFlags},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := rfc5444.DecodePacket(tc.data)
			if !errors.Is(err, tc.want) {
				t.Fatalf("error=%v, want errors.Is %v", err, tc.want)
			}
		})
	}
}

func TestDecodeAddressBlockRejectsMalformedBlocks(t *testing.T) {
	cases := []struct {
		name    string
		hexData string
		addrLen int
		want    error
	}{
		{name: "zero num-addr", hexData: "0000", addrLen: 4, want: rfc5444.ErrInvalidAddress},
		{name: "tail flag conflict", hexData: "0160", addrLen: 4, want: rfc5444.ErrInvalidFlags},
		{name: "prefix flag conflict", hexData: "0118", addrLen: 4, want: rfc5444.ErrInvalidFlags},
		{name: "head tail equality leaves no mid", hexData: "01c002aabb02ccdd", addrLen: 4, want: rfc5444.ErrInvalidLength},
		{name: "head tail sum exceeds address", hexData: "01c003aabbcc02ddee", addrLen: 4, want: rfc5444.ErrInvalidLength},
		{name: "truncated mid", hexData: "01000102", addrLen: 4, want: rfc5444.ErrTruncated},
		{name: "truncated head", hexData: "0180040102", addrLen: 4, want: rfc5444.ErrTruncated},
		{name: "prefix above address bits", hexData: "01100000000081", addrLen: 4, want: rfc5444.ErrInvalidPrefix},
		{name: "invalid address length", hexData: "0100", addrLen: 17, want: rfc5444.ErrInvalidAddress},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, _, err := rfc5444.DecodeAddressBlock(mustHex(t, tc.hexData), tc.addrLen)
			if !errors.Is(err, tc.want) {
				t.Fatalf("error=%v, want errors.Is %v", err, tc.want)
			}
		})
	}
}

func TestDecodeTLVBlockRejectsMalformedTLVs(t *testing.T) {
	cases := []struct {
		name       string
		hexData    string
		kind       rfc5444.TLVKind
		numAddress int
		want       error
	}{
		{name: "single and multi index conflict", hexData: "00020160", kind: rfc5444.TLVKindAddress, numAddress: 2, want: rfc5444.ErrInvalidFlags},
		{name: "extended length without value", hexData: "00020108", kind: rfc5444.TLVKindAddress, numAddress: 2, want: rfc5444.ErrInvalidFlags},
		{name: "index in message TLV", hexData: "00020140", kind: rfc5444.TLVKindMessage, numAddress: 0, want: rfc5444.ErrInvalidFlags},
		{name: "single index out of range", hexData: "0003014002", kind: rfc5444.TLVKindAddress, numAddress: 2, want: rfc5444.ErrIndexRange},
		{name: "range start after stop", hexData: "000401200201", kind: rfc5444.TLVKindAddress, numAddress: 2, want: rfc5444.ErrIndexRange},
		{name: "range stop out of range", hexData: "000401200002", kind: rfc5444.TLVKindAddress, numAddress: 2, want: rfc5444.ErrIndexRange},
		{name: "multi value not divisible", hexData: "00080134000103aabbcc", kind: rfc5444.TLVKindAddress, numAddress: 2, want: rfc5444.ErrInvalidTLV},
		{name: "block length exceeds data", hexData: "000a01100100", kind: rfc5444.TLVKindAddress, numAddress: 2, want: rfc5444.ErrTruncated},
		{name: "truncated TLV value", hexData: "0005011005aa", kind: rfc5444.TLVKindAddress, numAddress: 2, want: rfc5444.ErrTruncated},
		{name: "same type ranges overlap", hexData: "000707200002074001", kind: rfc5444.TLVKindAddress, numAddress: 4, want: rfc5444.ErrOverlappingTLV},
		{name: "all interval overlaps range", hexData: "0006070007200102", kind: rfc5444.TLVKindAddress, numAddress: 4, want: rfc5444.ErrOverlappingTLV},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, _, err := rfc5444.DecodeTLVBlock(mustHex(t, tc.hexData), tc.kind, tc.numAddress)
			if !errors.Is(err, tc.want) {
				t.Fatalf("error=%v, want errors.Is %v", err, tc.want)
			}
		})
	}
}

func TestPacketRejectsOverlappingSameTypeAddressTLVs(t *testing.T) {
	addresses := [][]byte{
		mustIPv4(t, "10.0.0.1"),
		mustIPv4(t, "10.0.0.2"),
		mustIPv4(t, "10.0.0.3"),
		mustIPv4(t, "10.0.0.4"),
	}
	block, err := rfc5444.NewAddressBlock(addresses, nil)
	if err != nil {
		t.Fatal(err)
	}
	addressBlockBytes, err := block.Encode()
	if err != nil {
		t.Fatal(err)
	}
	overlappingTLVBlock := mustHex(t, "000707200002074001")

	messageBody := append([]byte{0x00, 0x00}, addressBlockBytes...)
	messageBody = append(messageBody, overlappingTLVBlock...)
	messageSize := 4 + len(messageBody)
	message := []byte{0x01, 0x03, byte(messageSize >> 8), byte(messageSize)}
	message = append(message, messageBody...)
	packet := append([]byte{0x00}, message...)

	if _, err := rfc5444.DecodePacket(packet); !errors.Is(err, rfc5444.ErrOverlappingTLV) {
		t.Fatalf("DecodePacket error=%v, want ErrOverlappingTLV", err)
	}

	block.TLVs = []rfc5444.TLV{
		{Type: 7, IndexMode: rfc5444.IndexRange, IndexStart: 0, IndexStop: 2},
		{Type: 7, IndexMode: rfc5444.IndexSingle, IndexStart: 1},
	}
	if _, err := block.EncodeWithTLVBlock(); !errors.Is(err, rfc5444.ErrOverlappingTLV) {
		t.Fatalf("EncodeWithTLVBlock error=%v, want ErrOverlappingTLV", err)
	}
}

func TestDecodeMessageRejectsTrailingOctets(t *testing.T) {
	message := &rfc5444.Message{
		Type:          9,
		AddressLength: 4,
		AddressBlocks: []*rfc5444.AddressBlock{
			{Objects: []rfc5444.AddressObject{rfc5444.NewFullAddressObject(mustIPv4(t, "192.0.2.9"))}},
		},
	}
	encoded, err := message.Encode()
	if err != nil {
		t.Fatal(err)
	}
	trailing := append(append([]byte(nil), encoded...), 0x00)
	if _, err := rfc5444.DecodeMessage(trailing); !errors.Is(err, rfc5444.ErrInvalidMessageSize) {
		t.Fatalf("DecodeMessage error=%v, want ErrInvalidMessageSize", err)
	}
}
