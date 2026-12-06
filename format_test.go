package diskbuffer

import (
	"bytes"
	"testing"
)

func TestCRC32CKnownVector(t *testing.T) {
	got := checksumCRC32C([]byte("123456789"))
	const want uint32 = 0xe3069283 // CRC-32C (Castagnoli) check value.
	if got != want {
		t.Fatalf("CRC32C(123456789) = %#08x, want %#08x", got, want)
	}
}

func TestRecordFrameHeaderAndCRC(t *testing.T) {
	payload := []byte("observability-event")
	frame := encodeRecordFrame(0x1234, payload)
	if len(frame) != RecordHeaderSize+len(payload) {
		t.Fatalf("frame length = %d, want %d", len(frame), RecordHeaderSize+len(payload))
	}

	header, err := decodeFrameHeader(frame)
	if err != nil {
		t.Fatalf("decode header: %v", err)
	}
	if header.HeaderLength != RecordHeaderSize {
		t.Fatalf("HeaderLength = %d, want %d", header.HeaderLength, RecordHeaderSize)
	}
	if header.Version != recordVersion {
		t.Fatalf("Version = %d, want %d", header.Version, recordVersion)
	}
	if header.RecordID != 0x1234 {
		t.Fatalf("RecordID = %d, want %d", header.RecordID, 0x1234)
	}
	if header.PayloadLen != uint32(len(payload)) {
		t.Fatalf("PayloadLen = %d, want %d", header.PayloadLen, len(payload))
	}
	if header.Magic != RecordMagic {
		t.Fatalf("Magic = %q, want %q", header.Magic, RecordMagic)
	}
	if err := verifyPayloadCRC(frame[RecordHeaderSize:], header.PayloadCRC); err != nil {
		t.Fatalf("valid payload CRC rejected: %v", err)
	}
	if !bytes.Equal(frame[RecordHeaderSize:], payload) {
		t.Fatal("payload bytes were not copied after header")
	}

	corruptPayload := append([]byte(nil), frame...)
	corruptPayload[RecordHeaderSize] ^= 0xff
	corruptHeader, err := decodeFrameHeader(corruptPayload)
	if err != nil {
		t.Fatalf("decode header after payload corruption: %v", err)
	}
	if err := verifyPayloadCRC(corruptPayload[RecordHeaderSize:], corruptHeader.PayloadCRC); err != ErrPayloadCRC {
		t.Fatalf("payload CRC error = %v, want ErrPayloadCRC", err)
	}

	corruptHeaderFrame := append([]byte(nil), frame...)
	corruptHeaderFrame[8] ^= 0x01 // Flip one RecordID byte covered by HeaderCRC.
	if _, err := decodeFrameHeader(corruptHeaderFrame); err != ErrHeaderCRC {
		t.Fatalf("header corruption error = %v, want ErrHeaderCRC", err)
	}
}

func TestTailMarkerFrame(t *testing.T) {
	frame := encodeTailFrame(7, 123, 42, 999)
	if len(frame) != TailFrameSize {
		t.Fatalf("tail frame length = %d, want %d", len(frame), TailFrameSize)
	}
	header, err := decodeFrameHeader(frame)
	if err != nil {
		t.Fatalf("decode tail marker: %v", err)
	}
	if header.Magic != TailMagic || header.Flags != FlagTail {
		t.Fatalf("tail header magic=%q flags=%x", header.Magic, header.Flags)
	}
	if header.RecordID != 123 {
		t.Fatalf("tail last record ID = %d, want 123", header.RecordID)
	}
	if err := verifyPayloadCRC(frame[RecordHeaderSize:], header.PayloadCRC); err != nil {
		t.Fatalf("tail payload CRC: %v", err)
	}
}
