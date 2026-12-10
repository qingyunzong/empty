package sctp

import (
	"encoding/binary"
	"errors"
	"testing"
)

func testSCTPPacket(t *testing.T) *Packet {
	t.Helper()
	sack := SACK{
		CumulativeTSNAck: 41,
		AdvertisedRwnd:   128000,
		GapAckBlocks:     []GapAckBlock{{Start: 2, End: 3}, {Start: 5, End: 9}},
		DuplicateTSNs:    []uint32{44, 47},
	}
	sackChunk, err := sack.Chunk(0)
	if err != nil {
		t.Fatalf("sack.Chunk: %v", err)
	}
	data := DATA{
		TSN:              7,
		StreamIdentifier: 1,
		StreamSequence:   3,
		PayloadProtocol:  0,
		UserData:         []byte("hello-sctp"),
	}
	chunks := []Chunk{
		data.Chunk(0x03),
		sackChunk,
		{Type: ChunkType(200), Flags: 0xAB, Value: []byte{0xde, 0xad, 0xbe, 0xef, 0x00}},
	}
	header := Header{SourcePort: 5000, DestinationPort: 6000, VerificationTag: 0xdeadbeef}
	raw, err := MarshalPacket(header, chunks)
	if err != nil {
		t.Fatalf("MarshalPacket: %v", err)
	}
	packet, err := DecodePacket(raw)
	if err != nil {
		t.Fatalf("DecodePacket: %v", err)
	}
	return packet
}

func TestRoundTrip(t *testing.T) {
	packet := testSCTPPacket(t)
	if got := len(packet.Chunks); got != 3 {
		t.Fatalf("chunk count = %d, want 3", got)
	}
	if packet.Header.SourcePort != 5000 || packet.Header.DestinationPort != 6000 ||
		packet.Header.VerificationTag != 0xdeadbeef {
		t.Fatalf("header mismatch: %+v", packet.Header)
	}

	dataChunk := packet.Chunks[0]
	data, err := ParseDATA(dataChunk)
	if err != nil {
		t.Fatalf("ParseDATA: %v", err)
	}
	if data.TSN != 7 || data.StreamIdentifier != 1 || string(data.UserData) != "hello-sctp" {
		t.Fatalf("DATA mismatch: %+v", data)
	}
	if dataChunk.Flags != 0x03 {
		t.Fatalf("DATA flags = %#x", dataChunk.Flags)
	}

	sack, err := ParseSACK(packet.Chunks[1])
	if err != nil {
		t.Fatalf("ParseSACK: %v", err)
	}
	if sack.CumulativeTSNAck != 41 || sack.AdvertisedRwnd != 128000 {
		t.Fatalf("SACK fixed fields mismatch: %+v", sack)
	}
	if len(sack.GapAckBlocks) != 2 || sack.GapAckBlocks[1] != (GapAckBlock{Start: 5, End: 9}) {
		t.Fatalf("gap blocks mismatch: %+v", sack.GapAckBlocks)
	}
	if len(sack.DuplicateTSNs) != 2 || sack.DuplicateTSNs[1] != 47 {
		t.Fatalf("duplicate TSNs mismatch: %+v", sack.DuplicateTSNs)
	}

	unknown := packet.Chunks[2]
	if unknown.Type != ChunkType(200) || unknown.Flags != 0xAB ||
		len(unknown.Value) != 5 || unknown.Value[4] != 0 {
		t.Fatalf("unknown chunk passthrough mismatch: %+v", unknown)
	}

	encoded, err := packet.Marshal()
	if err != nil {
		t.Fatalf("packet.Marshal: %v", err)
	}
	original := packet.Raw()
	if len(encoded) != len(original) {
		t.Fatalf("re-encoded length %d != original %d", len(encoded), len(original))
	}
	for i := range encoded {
		if encoded[i] != original[i] {
			t.Fatalf("re-encoded byte %d differs", i)
		}
	}
}

func TestChecksumTamper(t *testing.T) {
	raw := testSCTPPacket(t).Raw()

	ok, err := VerifyChecksum(raw)
	if err != nil || !ok {
		t.Fatalf("VerifyChecksum = %v, %v; want true", ok, err)
	}

	tampered := append([]byte(nil), raw...)
	tampered[13] ^= 0xff
	if ok, err := VerifyChecksum(tampered); err != nil || ok {
		t.Fatalf("tampered VerifyChecksum = %v, %v; want false", ok, err)
	}
	if _, err := DecodePacket(tampered); !errors.Is(err, ErrChecksumMismatch) {
		t.Fatalf("DecodePacket tampered err = %v, want ErrChecksumMismatch", err)
	}

	badField := append([]byte(nil), raw...)
	binary.BigEndian.PutUint32(badField[8:], recomputeChecksum(raw)^0xffffffff)
	if _, err := DecodePacket(badField); !errors.Is(err, ErrChecksumMismatch) {
		t.Fatalf("bad checksum field err = %v, want ErrChecksumMismatch", err)
	}

	if _, err := DecodePacketConfig(tampered, DecodeConfig{VerifyChecksum: false}); err != nil {
		t.Fatalf("decode without checksum verification failed: %v", err)
	}
}

func TestMalformedChunks(t *testing.T) {
	base := testSCTPPacket(t).Raw()

	cases := []struct {
		name string
		off  int
		set  func([]byte)
		want error
	}{
		{name: "truncated chunk header", off: len(base) - 9, want: ErrTruncatedChunk},
		{name: "trailing padding removed", off: len(base) - 2, want: ErrChunkPaddingOverflow},
		{
			name: "chunk length below four",
			set:  func(b []byte) { binary.BigEndian.PutUint16(b[14:], 3) },
			want: ErrChunkLengthTooSmall,
		},
		{
			name: "chunk length beyond packet",
			set:  func(b []byte) { binary.BigEndian.PutUint16(b[14:], 0xffff) },
			want: ErrChunkLengthOverflow,
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			malformed := append([]byte(nil), base...)
			if tc.set != nil {
				tc.set(malformed)
			} else {
				malformed = malformed[:tc.off]
			}
			_, err := DecodePacketConfig(malformed, DecodeConfig{VerifyChecksum: false})
			if !errors.Is(err, tc.want) {
				t.Fatalf("err = %v, want %v", err, tc.want)
			}
		})
	}
}

func TestPaddingOverflow(t *testing.T) {
	body := []byte{
		0x01, 0x00, 0x00, 0x05,
		0xaa,
		0x00, 0x00,
	}
	raw := make([]byte, CommonHeaderLength+len(body))
	copy(raw[CommonHeaderLength:], body)
	binary.BigEndian.PutUint32(raw[8:], recomputeChecksum(raw))

	if _, err := DecodePacket(raw); !errors.Is(err, ErrChunkPaddingOverflow) {
		t.Fatalf("err = %v, want ErrChunkPaddingOverflow", err)
	}
}

func TestShortPacketAndSizeLimit(t *testing.T) {
	if _, err := DecodePacket(make([]byte, 11)); !errors.Is(err, ErrShortPacket) {
		t.Fatalf("short packet err = %v", err)
	}
	raw := testSCTPPacket(t).Raw()
	if _, err := DecodePacketConfig(raw, DecodeConfig{
		VerifyChecksum: true,
		MaxPacketSize:  len(raw) - 1,
	}); !errors.Is(err, ErrPacketTooLarge) {
		t.Fatalf("size limit err = %v", err)
	}
}

func TestWalkPacket(t *testing.T) {
	raw := testSCTPPacket(t).Raw()
	count := 0
	header, err := WalkPacket(raw, true, func(index int, chunk Chunk) error {
		count++
		return nil
	})
	if err != nil {
		t.Fatalf("WalkPacket: %v", err)
	}
	if count != 3 || header.VerificationTag != 0xdeadbeef {
		t.Fatalf("walk count=%d header=%+v", count, header)
	}
	if _, err := WalkPacket(raw, true, nil); !errors.Is(err, errNilVisitor) {
		t.Fatalf("nil visitor err = %v", err)
	}
}
