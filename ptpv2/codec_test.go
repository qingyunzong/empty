package ptpv2_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math/rand"
	"reflect"
	"testing"

	"prescreen.local/ps-c827910a5b/ptpv2"
)

func TestSupportedMessagesRoundTrip(t *testing.T) {
	for _, messageType := range mixedTypes {
		messageType := messageType
		t.Run(messageType.String(), func(t *testing.T) {
			want := buildSampleMessage(messageType, 7, 42)
			frame := mustEncodeMessage(t, want)
			want.Header.MessageLength = uint16(len(frame))

			got, err := ptpv2.DecodeMessage(frame)
			if err != nil {
				t.Fatalf("DecodeMessage failed: %v", err)
			}
			if !reflect.DeepEqual(want, got) {
				t.Fatalf("decoded message does not match encoded model\nwant: %#v\ngot:  %#v", want, got)
			}

			reencoded, err := ptpv2.EncodeMessage(got)
			if err != nil {
				t.Fatalf("re-encode failed: %v", err)
			}
			if !bytes.Equal(frame, reencoded) {
				t.Fatalf("round-trip bytes differ\noriginal:  %x\nreencoded: %x", frame, reencoded)
			}
			if got.Header.MessageLength != uint16(len(frame)) {
				t.Fatalf("length=%d, frame=%d", got.Header.MessageLength, len(frame))
			}
		})
	}
}

func TestPTPv21MinorVersionRoundTrip(t *testing.T) {
	message := buildSampleMessage(ptpv2.MessageAnnounce, 3, 9)
	message.Header.MinorVersion = ptpv2.MinorVersion2019
	frame := mustEncodeMessage(t, message)
	if frame[1] != 0x12 {
		t.Fatalf("PTPv2.1 version octet = 0x%02x, want 0x12", frame[1])
	}

	decoded, err := ptpv2.DecodeMessage(frame)
	if err != nil {
		t.Fatalf("PTPv2.1 frame rejected: %v", err)
	}
	if decoded.Header.Version != 2 || decoded.Header.MinorVersion != 1 {
		t.Fatalf("version decoded as major=%d minor=%d", decoded.Header.Version, decoded.Header.MinorVersion)
	}
	reencoded := mustEncodeMessage(t, decoded)
	if !bytes.Equal(frame, reencoded) {
		t.Fatalf("PTPv2.1 round-trip bytes differ")
	}
}

func TestGoldenSyncWireMapping(t *testing.T) {
	raw := []byte{
		0x10, 0x02, 0x00, 0x2c, 0x07, 0x00, 0x02, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
		0xaa, 0xbb, 0xcc, 0xdd,
		0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
		0x00, 0x01,
		0x12, 0x34,
		0x00, 0xfd,
		0x00, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
	}

	message, err := ptpv2.Decode(raw)
	if err != nil {
		t.Fatalf("Decode failed: %v", err)
	}
	header := message.Header
	if header.TransportSpecific != 1 || header.Type != ptpv2.MessageSync {
		t.Fatalf("first octet decoded as transport=%d type=%s", header.TransportSpecific, header.Type)
	}
	if header.Version != 2 || header.MinorVersion != 0 || header.MessageLength != 44 {
		t.Fatalf("version/length wrong: %+v", header)
	}
	if header.DomainNumber != 7 || header.ReservedOctet5 != 0 {
		t.Fatalf("domain/reserved wrong: domain=%d reserved=%d", header.DomainNumber, header.ReservedOctet5)
	}
	if header.Flags != 0x0200 || header.CorrectionField != 1 {
		t.Fatalf("flags/correction wrong: flags=0x%04x correction=%d", header.Flags, header.CorrectionField)
	}
	if header.Reserved16 != [4]byte{0xaa, 0xbb, 0xcc, 0xdd} {
		t.Fatalf("reserved16 wrong: %x", header.Reserved16)
	}
	if header.SourcePort.ClockIdentity != (ptpv2.ClockIdentity{1, 2, 3, 4, 5, 6, 7, 8}) {
		t.Fatalf("clock identity wrong: %s", header.SourcePort.ClockIdentity)
	}
	if header.SourcePort.PortNumber != 1 || header.SequenceID != 0x1234 {
		t.Fatalf("port/sequence wrong: port=%d sequence=0x%x", header.SourcePort.PortNumber, header.SequenceID)
	}
	if header.ControlField != 0 || header.LogMessageInterval != -3 {
		t.Fatalf("control/interval wrong: control=%d interval=%d", header.ControlField, header.LogMessageInterval)
	}
	if message.OriginTimestamp.Seconds != 0x11223344 || message.OriginTimestamp.Nanoseconds != 0x55667788 {
		t.Fatalf("timestamp wrong: %+v", message.OriginTimestamp)
	}
	if len(message.TLVs) != 0 {
		t.Fatalf("unexpected TLVs: %+v", message.TLVs)
	}

	encoded, err := ptpv2.Encode(message)
	if err != nil {
		t.Fatalf("Encode failed: %v", err)
	}
	if !bytes.Equal(encoded, raw) {
		t.Fatalf("golden frame re-encoding differs\nwant %x\ngot  %x", raw, encoded)
	}
}

func TestDecodeMalformedStable(t *testing.T) {
	syncFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageSync, 0, 1))
	delayRespFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageDelayResp, 0, 2))
	announceFrame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageAnnounce, 2, 3))

	declared := func(data []byte, length int) []byte {
		result := append([]byte(nil), data...)
		binary.BigEndian.PutUint16(result[2:4], uint16(length))
		return result
	}

	oddTLV := make([]byte, 49)
	copy(oddTLV, syncFrame[:44])
	binary.BigEndian.PutUint16(oddTLV[2:4], 49)
	oddTLV[44], oddTLV[45] = 0x00, 0x03
	binary.BigEndian.PutUint16(oddTLV[46:48], 1)
	oddTLV[48] = 0xaa

	outOfBoundsTLV := make([]byte, 48)
	copy(outOfBoundsTLV, syncFrame[:44])
	binary.BigEndian.PutUint16(outOfBoundsTLV[2:4], 48)
	outOfBoundsTLV[44], outOfBoundsTLV[45] = 0x00, 0x03
	binary.BigEndian.PutUint16(outOfBoundsTLV[46:48], 100)

	truncatedTLVHeader := make([]byte, 47)
	copy(truncatedTLVHeader, syncFrame[:44])
	binary.BigEndian.PutUint16(truncatedTLVHeader[2:4], 47)
	truncatedTLVHeader[44], truncatedTLVHeader[45], truncatedTLVHeader[46] = 0x00, 0x03, 0x00

	shortHeaderLength := make([]byte, 34)
	copy(shortHeaderLength, syncFrame[:34])
	binary.BigEndian.PutUint16(shortHeaderLength[2:4], 33)

	syncTooShortBody := declared(syncFrame[:44], 43)
	syncHeaderOnly := declared(syncFrame[:34], 34)
	delayRespTooShort := declared(delayRespFrame[:54], 53)
	announceTooShort := declared(announceFrame[:64], 63)
	truncatedDeclared := declared(syncFrame[:44], 100)
	badVersion := append([]byte(nil), syncFrame...)
	badVersion[1] = 0x01
	badMinor := append([]byte(nil), syncFrame...)
	badMinor[1] = 0x22
	unsupportedType := make([]byte, 34)
	copy(unsupportedType, syncFrame[:34])
	unsupportedType[0] = 0x08
	binary.BigEndian.PutUint16(unsupportedType[2:4], 34)

	cases := []struct {
		name    string
		data    []byte
		want    ptpv2.ErrorKind
		options []ptpv2.Option
	}{
		{name: "empty", data: nil, want: ptpv2.KindHeaderTooShort},
		{name: "less than header", data: make([]byte, 33), want: ptpv2.KindHeaderTooShort},
		{name: "declared length below header", data: shortHeaderLength, want: ptpv2.KindLengthConflict},
		{name: "sync length below minimum", data: syncTooShortBody, want: ptpv2.KindBodyTooShort},
		{name: "sync header only", data: syncHeaderOnly, want: ptpv2.KindBodyTooShort},
		{name: "delay response body short", data: delayRespTooShort, want: ptpv2.KindBodyTooShort},
		{name: "announce body short", data: announceTooShort, want: ptpv2.KindBodyTooShort},
		{name: "declared frame truncated", data: truncatedDeclared, want: ptpv2.KindTruncated},
		{name: "bad major version", data: badVersion, want: ptpv2.KindInvalidVersion},
		{name: "unsupported minor version", data: badMinor, want: ptpv2.KindInvalidVersion},
		{name: "unsupported type", data: unsupportedType, want: ptpv2.KindUnsupportedMessageType},
		{name: "tlv odd length", data: oddTLV, want: ptpv2.KindTLVOddLength},
		{name: "tlv out of bounds", data: outOfBoundsTLV, want: ptpv2.KindTLVOutOfBounds},
		{name: "tlv header truncated", data: truncatedTLVHeader, want: ptpv2.KindTLVTruncated},
		{name: "domain policy", data: syncFrame, want: ptpv2.KindInvalidDomain, options: []ptpv2.Option{ptpv2.WithAllowedDomains(1)}},
		{name: "transport policy", data: syncFrame, want: ptpv2.KindInvalidTransportSpecific, options: []ptpv2.Option{ptpv2.WithAllowedTransportSpecific(0)}},
	}

	for _, testCase := range cases {
		testCase := testCase
		t.Run(testCase.name, func(t *testing.T) {
			message, err := ptpv2.DecodeMessage(testCase.data, testCase.options...)
			if err == nil {
				t.Fatalf("expected error kind %s, got message %#v", testCase.want, message)
			}
			if message != nil {
				t.Fatalf("decoder returned message alongside error: %#v", message)
			}
			var parseErr *ptpv2.ParseError
			if !errors.As(err, &parseErr) {
				t.Fatalf("error is not *ParseError: %T %v", err, err)
			}
			if parseErr.Kind != testCase.want {
				t.Fatalf("kind=%s, want %s (error: %v)", parseErr.Kind, testCase.want, err)
			}
		})
	}
}

func TestNonDefaultVersionPolicyAcceptsMinorTwo(t *testing.T) {
	frame := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageSync, 0, 1))
	frame[1] = 0x22

	if _, err := ptpv2.DecodeMessage(frame); err == nil {
		t.Fatal("default policy should reject minor version 2")
	}
	message, err := ptpv2.DecodeMessage(frame, ptpv2.WithAllowedMinorVersions(2))
	if err != nil {
		t.Fatalf("configured minor version rejected: %v", err)
	}
	if message.Header.MinorVersion != 2 {
		t.Fatalf("minor version=%d", message.Header.MinorVersion)
	}
}

func TestDecodeRandomBytesNeverPanics(t *testing.T) {
	random := rand.New(rand.NewSource(0x515858))
	for iteration := 0; iteration < 20000; iteration++ {
		length := random.Intn(300)
		data := make([]byte, length)
		_, _ = random.Read(data)
		_, _ = ptpv2.DecodeMessage(data)
	}

	mutations := [][]byte{
		mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageAnnounce, 1, 1)),
		mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageDelayResp, 2, 2)),
	}
	for _, source := range mutations {
		for offset := 0; offset < len(source); offset++ {
			mutated := append([]byte(nil), source...)
			mutated[offset] ^= 0xff
			_, _ = ptpv2.DecodeMessage(mutated)
		}
	}
}
