package rfc5444_test

import (
	"encoding/binary"
	"encoding/hex"
	"net"
	"reflect"
	"testing"

	"prescreen.local/ps-bab6ad174c/rfc5444"
)

func mustHex(t *testing.T, value string) []byte {
	t.Helper()
	raw, err := hex.DecodeString(value)
	if err != nil {
		t.Fatalf("invalid hex %q: %v", value, err)
	}
	return raw
}

func mustIPv4(t *testing.T, value string) []byte {
	t.Helper()
	ip := net.ParseIP(value).To4()
	if ip == nil {
		t.Fatalf("invalid IPv4 %q", value)
	}
	return append([]byte(nil), ip...)
}

func mustIPv6(t *testing.T, value string) []byte {
	t.Helper()
	ip := net.ParseIP(value).To16()
	if ip == nil {
		t.Fatalf("invalid IPv6 %q", value)
	}
	return append([]byte(nil), ip...)
}

func requireEqualBytes(t *testing.T, got, want []byte, what string) {
	t.Helper()
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("%s mismatch\n got: %s\nwant: %s", what, hex.EncodeToString(got), hex.EncodeToString(want))
	}
}

func TestIPv4CommonHeadCompressionExactBytes(t *testing.T) {
	block, err := rfc5444.NewAddressBlock([][]byte{
		mustIPv4(t, "192.168.1.10"),
		mustIPv4(t, "192.168.1.20"),
	}, nil)
	if err != nil {
		t.Fatal(err)
	}

	encoded, err := block.Encode()
	if err != nil {
		t.Fatal(err)
	}
	want := mustHex(t, "028003c0a8010a14")
	requireEqualBytes(t, encoded, want, "IPv4 head-compressed address block")

	decoded, consumed, err := rfc5444.DecodeAddressBlock(encoded, rfc5444.IPv4AddressLength)
	if err != nil {
		t.Fatal(err)
	}
	if consumed != len(encoded) {
		t.Fatalf("consumed=%d want %d", consumed, len(encoded))
	}
	if len(decoded.Objects) != 2 {
		t.Fatalf("objects=%d want 2", len(decoded.Objects))
	}
	requireEqualBytes(t, decoded.Objects[0].Address, mustIPv4(t, "192.168.1.10"), "address 0")
	requireEqualBytes(t, decoded.Objects[1].Address, mustIPv4(t, "192.168.1.20"), "address 1")
	if decoded.HeadLength != 3 || !decoded.HasHead || decoded.TailMode != rfc5444.TailNone {
		t.Fatalf("unexpected decoded compression metadata: %+v", decoded)
	}
}

func TestIPv6CommonPrefixCompressionRoundTrip(t *testing.T) {
	addresses := [][]byte{
		mustIPv6(t, "2001:db8::1"),
		mustIPv6(t, "2001:db8::2"),
	}
	block, err := rfc5444.NewAddressBlock(addresses, nil)
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := block.Encode()
	if err != nil {
		t.Fatal(err)
	}

	if encoded[0] != 2 || encoded[1]&rfc5444.AddressFlagHasHead == 0 {
		t.Fatalf("expected num=2 and ahashead, got %s", hex.EncodeToString(encoded))
	}
	if encoded[2] != 15 {
		t.Fatalf("head-length=%d want 15: %s", encoded[2], hex.EncodeToString(encoded))
	}
	wantPrefix := append([]byte{0x20, 0x01, 0x0d, 0xb8}, make([]byte, 11)...)
	requireEqualBytes(t, encoded[3:18], wantPrefix, "IPv6 common head")
	requireEqualBytes(t, encoded[18:20], []byte{0x01, 0x02}, "IPv6 individual mids")

	decoded, _, err := rfc5444.DecodeAddressBlock(encoded, rfc5444.IPv6AddressLength)
	if err != nil {
		t.Fatal(err)
	}
	for i, want := range addresses {
		requireEqualBytes(t, decoded.Objects[i].Address, want, "IPv6 address")
	}
}

func TestZeroTailCompressionExactBytes(t *testing.T) {
	block, err := rfc5444.NewAddressBlock([][]byte{
		mustIPv4(t, "10.0.0.0"),
		mustIPv4(t, "10.0.1.0"),
	}, nil)
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := block.Encode()
	if err != nil {
		t.Fatal(err)
	}

	// num=2, ahashead|ahaszerotail, head-length=2, head=10.0,
	// tail-length=1, mid values 00 and 01; the zero tail is omitted.
	want := mustHex(t, "02a0020a00010001")
	requireEqualBytes(t, encoded, want, "zero-tail address block")

	decoded, _, err := rfc5444.DecodeAddressBlock(encoded, 4)
	if err != nil {
		t.Fatal(err)
	}
	requireEqualBytes(t, decoded.Objects[0].Address, mustIPv4(t, "10.0.0.0"), "zero-tail address 0")
	requireEqualBytes(t, decoded.Objects[1].Address, mustIPv4(t, "10.0.1.0"), "zero-tail address 1")
	if decoded.TailMode != rfc5444.TailZero || decoded.TailLength != 1 {
		t.Fatalf("tail metadata = %v/%d", decoded.TailMode, decoded.TailLength)
	}
}

func TestFullNonZeroTailCompression(t *testing.T) {
	block, err := rfc5444.NewAddressBlock([][]byte{
		mustIPv4(t, "192.168.1.10"),
		mustIPv4(t, "10.0.0.10"),
	}, nil)
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := block.Encode()
	if err != nil {
		t.Fatal(err)
	}
	want := mustHex(t, "0240010ac0a8010a0000")
	requireEqualBytes(t, encoded, want, "full-tail address block")

	decoded, _, err := rfc5444.DecodeAddressBlock(encoded, 4)
	if err != nil {
		t.Fatal(err)
	}
	requireEqualBytes(t, decoded.Objects[0].Address, mustIPv4(t, "192.168.1.10"), "full-tail address 0")
	requireEqualBytes(t, decoded.Objects[1].Address, mustIPv4(t, "10.0.0.10"), "full-tail address 1")
	if decoded.TailMode != rfc5444.TailFull || string(decoded.Tail) != "\x0a" {
		t.Fatalf("unexpected tail: mode=%v tail=%s", decoded.TailMode, hex.EncodeToString(decoded.Tail))
	}
}

func TestSingleAndMultiplePrefixLengths(t *testing.T) {
	single, err := rfc5444.NewAddressBlock([][]byte{
		mustIPv4(t, "192.168.1.1"),
		mustIPv4(t, "192.168.1.2"),
	}, []int{24})
	if err != nil {
		t.Fatal(err)
	}
	encodedSingle, err := single.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if encodedSingle[1]&rfc5444.AddressFlagHasSinglePrefix == 0 {
		t.Fatalf("single prefix flag missing: %s", hex.EncodeToString(encodedSingle))
	}
	if encodedSingle[len(encodedSingle)-1] != 24 {
		t.Fatalf("last byte=%d want 24", encodedSingle[len(encodedSingle)-1])
	}
	decodedSingle, _, err := rfc5444.DecodeAddressBlock(encodedSingle, 4)
	if err != nil {
		t.Fatal(err)
	}
	for i, object := range decodedSingle.Objects {
		if !object.HasPrefixLength || object.PrefixLength != 24 {
			t.Fatalf("object %d prefix=%d explicit=%v", i, object.PrefixLength, object.HasPrefixLength)
		}
	}

	multiple, err := rfc5444.NewAddressBlock([][]byte{
		mustIPv6(t, "2001:db8:1::1"),
		mustIPv6(t, "2001:db8:1::2"),
	}, []int{64, 128})
	if err != nil {
		t.Fatal(err)
	}
	encodedMultiple, err := multiple.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if encodedMultiple[1]&rfc5444.AddressFlagHasMultiplePrefix == 0 {
		t.Fatalf("multiple prefix flag missing: %s", hex.EncodeToString(encodedMultiple))
	}
	decodedMultiple, _, err := rfc5444.DecodeAddressBlock(encodedMultiple, 16)
	if err != nil {
		t.Fatal(err)
	}
	if got := []int{decodedMultiple.Objects[0].PrefixLength, decodedMultiple.Objects[1].PrefixLength}; !reflect.DeepEqual(got, []int{64, 128}) {
		t.Fatalf("prefixes=%v want [64 128]", got)
	}
}

func TestMixedIPv4IPv6AcrossMessagesInOnePacket(t *testing.T) {
	ipv4Block, err := rfc5444.NewAddressBlock([][]byte{
		mustIPv4(t, "192.168.1.1"),
		mustIPv4(t, "192.168.1.2"),
	}, []int{24})
	if err != nil {
		t.Fatal(err)
	}
	ipv6Block, err := rfc5444.NewAddressBlock([][]byte{
		mustIPv6(t, "2001:db8:1::1"),
		mustIPv6(t, "2001:db8:1::2"),
	}, []int{64})
	if err != nil {
		t.Fatal(err)
	}
	packet := &rfc5444.Packet{
		Messages: []*rfc5444.Message{
			{Type: 1, AddressLength: 4, AddressBlocks: []*rfc5444.AddressBlock{ipv4Block}},
			{Type: 2, AddressLength: 16, AddressBlocks: []*rfc5444.AddressBlock{ipv6Block}},
		},
	}
	encoded, err := packet.Encode()
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := rfc5444.DecodePacket(encoded)
	if err != nil {
		t.Fatal(err)
	}
	if len(decoded.Messages) != 2 {
		t.Fatalf("messages=%d want 2", len(decoded.Messages))
	}
	if decoded.Messages[0].AddressLength != 4 || decoded.Messages[1].AddressLength != 16 {
		t.Fatalf("address lengths=%d,%d want 4,16", decoded.Messages[0].AddressLength, decoded.Messages[1].AddressLength)
	}
	requireEqualBytes(t, decoded.Messages[0].AddressBlocks[0].Objects[0].Address, mustIPv4(t, "192.168.1.1"), "IPv4 in mixed packet")
	requireEqualBytes(t, decoded.Messages[1].AddressBlocks[0].Objects[1].Address, mustIPv6(t, "2001:db8:1::2"), "IPv6 in mixed packet")
	if decoded.Messages[0].AddressBlocks[0].Objects[0].PrefixLength != 24 {
		t.Fatalf("IPv4 prefix lost")
	}
	if decoded.Messages[1].AddressBlocks[0].Objects[0].PrefixLength != 64 {
		t.Fatalf("IPv6 prefix lost")
	}

	_, err = rfc5444.NewAddressBlock([][]byte{mustIPv4(t, "192.0.2.1"), mustIPv6(t, "2001:db8::1")}, nil)
	if err == nil {
		t.Fatal("mixed address lengths inside one AddressBlock must be rejected")
	}
}

func TestPacketAndMessageHeadersAllOptionalFieldsRoundTrip(t *testing.T) {
	addressBlock, err := rfc5444.NewAddressBlock([][]byte{
		mustIPv4(t, "192.168.1.10"),
		mustIPv4(t, "192.168.1.20"),
		mustIPv4(t, "192.168.1.30"),
		mustIPv4(t, "192.168.1.40"),
	}, nil)
	if err != nil {
		t.Fatal(err)
	}
	addressBlock.TLVs = []rfc5444.TLV{
		{Type: 20, HasValue: true, Value: []byte{0x10}},
		{Type: 21, IndexMode: rfc5444.IndexSingle, IndexStart: 1, HasValue: true, Value: []byte{0x7e}},
		{
			Type: 22, IndexMode: rfc5444.IndexRange, IndexStart: 1, IndexStop: 2,
			HasValue: true, MultiValue: true, Value: []byte{0x11, 0x22},
		},
	}
	message := &rfc5444.Message{
		Type:              0x80,
		AddressLength:     4,
		HasOriginator:     true,
		Originator:        mustIPv4(t, "192.0.2.1"),
		HasHopLimit:       true,
		HopLimit:          255,
		HasHopCount:       true,
		HopCount:          3,
		HasSequenceNumber: true,
		SequenceNumber:    0xabcd,
		TLVs: []rfc5444.TLV{
			{Type: 4, HasTypeExtension: true, TypeExtension: 0x09, HasValue: true, Value: []byte("msg-tlv")},
		},
		AddressBlocks: []*rfc5444.AddressBlock{addressBlock},
	}
	messageBytes, err := message.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if messageBytes[1] != 0xf3 {
		t.Fatalf("msg-flags/mal byte=%#02x want 0xf3", messageBytes[1])
	}
	if binary.BigEndian.Uint16(messageBytes[2:4]) != uint16(len(messageBytes)) {
		t.Fatalf("msg-size mismatch: header=%d actual=%d", binary.BigEndian.Uint16(messageBytes[2:4]), len(messageBytes))
	}

	packet := &rfc5444.Packet{
		HasSequenceNumber: true,
		SequenceNumber:    0x1234,
		HasTLVBlock:       true,
		TLVs: []rfc5444.TLV{
			{Type: 1, HasValue: true, Value: []byte{0xaa, 0xbb}},
		},
		Messages: []*rfc5444.Message{message},
	}
	packetBytes, err := packet.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if packetBytes[0] != 0x0c {
		t.Fatalf("packet header byte=%#02x want 0x0c", packetBytes[0])
	}
	if binary.BigEndian.Uint16(packetBytes[1:3]) != 0x1234 {
		t.Fatalf("packet sequence=%x want 1234", binary.BigEndian.Uint16(packetBytes[1:3]))
	}

	decodedPacket, err := rfc5444.DecodePacket(packetBytes)
	if err != nil {
		t.Fatal(err)
	}
	if !decodedPacket.HasSequenceNumber || decodedPacket.SequenceNumber != 0x1234 {
		t.Fatalf("packet sequence not decoded: %+v", decodedPacket)
	}
	if !decodedPacket.HasTLVBlock || len(decodedPacket.TLVs) != 1 {
		t.Fatalf("packet TLV block not decoded: %+v", decodedPacket)
	}
	if got := decodedPacket.TLVs[0]; got.Type != 1 || !got.HasValue || !reflect.DeepEqual(got.Value, []byte{0xaa, 0xbb}) {
		t.Fatalf("packet TLV mismatch: %+v", got)
	}

	decodedMessage := decodedPacket.Messages[0]
	if decodedMessage.Type != 0x80 || decodedMessage.AddressLength != 4 || decodedMessage.Size != len(messageBytes) {
		t.Fatalf("message header mismatch: %+v", decodedMessage)
	}
	if !decodedMessage.HasOriginator || !reflect.DeepEqual(decodedMessage.Originator, mustIPv4(t, "192.0.2.1")) {
		t.Fatalf("originator mismatch: %+v", decodedMessage)
	}
	if !decodedMessage.HasHopLimit || decodedMessage.HopLimit != 255 ||
		!decodedMessage.HasHopCount || decodedMessage.HopCount != 3 ||
		!decodedMessage.HasSequenceNumber || decodedMessage.SequenceNumber != 0xabcd {
		t.Fatalf("optional message fields mismatch: %+v", decodedMessage)
	}
	if len(decodedMessage.TLVs) != 1 || decodedMessage.TLVs[0].TypeExtension != 0x09 ||
		!reflect.DeepEqual(decodedMessage.TLVs[0].Value, []byte("msg-tlv")) {
		t.Fatalf("message TLV mismatch: %+v", decodedMessage.TLVs)
	}

	decodedBlock := decodedMessage.AddressBlocks[0]
	if len(decodedBlock.TLVs) != 3 {
		t.Fatalf("address TLV count=%d want 3: %+v", len(decodedBlock.TLVs), decodedBlock.TLVs)
	}
	byType := make(map[uint8]rfc5444.TLV)
	for _, tlv := range decodedBlock.TLVs {
		byType[tlv.Type] = tlv
	}
	single := byType[21]
	if single.IndexMode != rfc5444.IndexSingle || single.IndexStart != 1 || single.IndexStop != 1 {
		t.Fatalf("single index mapping mismatch: %+v", single)
	}
	singleValues, err := single.SplitValues(len(decodedBlock.Objects))
	if err != nil {
		t.Fatal(err)
	}
	if len(singleValues) != 1 || !reflect.DeepEqual(singleValues[0], []byte{0x7e}) {
		t.Fatalf("single values=%v", singleValues)
	}
	multi := byType[22]
	if multi.IndexMode != rfc5444.IndexRange || multi.IndexStart != 1 || multi.IndexStop != 2 || !multi.MultiValue {
		t.Fatalf("multi-index TLV mapping mismatch: %+v", multi)
	}
	multiValues, err := multi.SplitValues(len(decodedBlock.Objects))
	if err != nil {
		t.Fatal(err)
	}
	if len(multiValues) != 2 || !reflect.DeepEqual(multiValues[0], []byte{0x11}) || !reflect.DeepEqual(multiValues[1], []byte{0x22}) {
		t.Fatalf("split multi-values=%v", multiValues)
	}
	all := byType[20]
	allValues, err := all.SplitValues(len(decodedBlock.Objects))
	if err != nil {
		t.Fatal(err)
	}
	if len(allValues) != 4 {
		t.Fatalf("all-address values count=%d want 4", len(allValues))
	}
	for i, value := range allValues {
		if !reflect.DeepEqual(value, []byte{0x10}) {
			t.Fatalf("all value %d=%x want 10", i, value)
		}
	}
}

func TestMultiValueTLVWireFlagsAndLength(t *testing.T) {
	block, err := rfc5444.EncodeTLVBlock([]rfc5444.TLV{{
		Type: 22, IndexMode: rfc5444.IndexRange, IndexStart: 1, IndexStop: 2,
		HasValue: true, MultiValue: true, Value: []byte{0x11, 0x22},
	}}, rfc5444.TLVKindAddress, 4)
	if err != nil {
		t.Fatal(err)
	}
	want := mustHex(t, "000716340102021122")
	requireEqualBytes(t, block, want, "multi-value TLV block")
}

func TestTLVExtendedLengthRoundTrip(t *testing.T) {
	value := make([]byte, 300)
	for i := range value {
		value[i] = byte(i % 251)
	}
	block, err := rfc5444.EncodeTLVBlock([]rfc5444.TLV{{
		Type:     30,
		HasValue: true,
		Value:    value,
	}}, rfc5444.TLVKindPacket, 0)
	if err != nil {
		t.Fatal(err)
	}
	if block[2] != 0x1e || block[3] != rfc5444.TLVFlagHasValue|rfc5444.TLVFlagExtendedLength {
		t.Fatalf("extended TLV header mismatch: %s", hex.EncodeToString(block[:6]))
	}
	if binary.BigEndian.Uint16(block[4:6]) != 300 {
		t.Fatalf("extended length=%d want 300", binary.BigEndian.Uint16(block[4:6]))
	}

	decoded, consumed, err := rfc5444.DecodeTLVBlock(block, rfc5444.TLVKindPacket, 0)
	if err != nil {
		t.Fatal(err)
	}
	if consumed != len(block) || len(decoded.TLVs) != 1 {
		t.Fatalf("consumed=%d block=%d tlvs=%d", consumed, len(block), len(decoded.TLVs))
	}
	if !decoded.TLVs[0].ExtendedLength || !reflect.DeepEqual(decoded.TLVs[0].Value, value) {
		t.Fatalf("extended TLV round-trip mismatch: extended=%v valueLen=%d",
			decoded.TLVs[0].ExtendedLength, len(decoded.TLVs[0].Value))
	}
}

func TestRoundTripRandomAddressBlocks(t *testing.T) {
	// Deterministic pseudo-random coverage keeps the test reproducible.
	seed := int64(5444)
	for iteration := 0; iteration < 100; iteration++ {
		seed = seed*6364136223846793005 + 1442695040888963407
		random := uint64(seed)
		addressLength := 4
		if random&1 == 1 {
			addressLength = 16
		}
		count := 1 + int((random>>8)%8)
		addresses := make([][]byte, count)
		prefixes := make([]int, count)
		usePrefixes := iteration%2 == 0
		for i := range addresses {
			address := make([]byte, addressLength)
			for j := range address {
				seed = seed*6364136223846793005 + 1442695040888963407
				address[j] = byte(seed >> 33)
			}
			addresses[i] = address
			prefixes[i] = int((random >> uint(12+i)) % uint64(8*addressLength+1))
		}

		var block *rfc5444.AddressBlock
		var err error
		if usePrefixes {
			block, err = rfc5444.NewAddressBlock(addresses, prefixes)
		} else {
			block, err = rfc5444.NewAddressBlock(addresses, nil)
		}
		if err != nil {
			t.Fatalf("iteration %d NewAddressBlock: %v", iteration, err)
		}
		encoded, err := block.Encode()
		if err != nil {
			t.Fatalf("iteration %d Encode: %v", iteration, err)
		}
		decoded, consumed, err := rfc5444.DecodeAddressBlock(encoded, addressLength)
		if err != nil {
			t.Fatalf("iteration %d Decode: %v bytes=%s", iteration, err, hex.EncodeToString(encoded))
		}
		if consumed != len(encoded) {
			t.Fatalf("iteration %d consumed=%d len=%d", iteration, consumed, len(encoded))
		}
		if len(decoded.Objects) != count {
			t.Fatalf("iteration %d count=%d", iteration, len(decoded.Objects))
		}
		for i := range addresses {
			requireEqualBytes(t, decoded.Objects[i].Address, addresses[i], "random address")
			if usePrefixes && decoded.Objects[i].PrefixLength != prefixes[i] {
				t.Fatalf("iteration %d prefix %d=%d want %d", iteration, i, decoded.Objects[i].PrefixLength, prefixes[i])
			}
		}
	}
}
