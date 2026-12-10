package ldp

import (
	"bytes"
	"errors"
	"testing"
)

func TestParseStandaloneMessageAndVerifyReport(t *testing.T) {
	capturedHello := []byte{
		0x01, 0x00, 0x00, 0x1c, 0x00, 0x00, 0x17, 0xbf,
		0x04, 0x00, 0x00, 0x04, 0x00, 0x2d, 0xc0, 0x00,
		0x04, 0x01, 0x00, 0x04, 0x8c, 0x03, 0x03, 0x03,
		0x04, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00,
	}
	message, err := ParseMessage(capturedHello)
	if err != nil {
		t.Fatalf("ParseMessage failed: %v", err)
	}
	if message.Type != MessageHello || message.MessageID != 0x000017bf || len(message.TLVs) != 3 {
		t.Fatalf("unexpected standalone message: %+v", message)
	}

	stream := encodeMust(t, samplePDU())
	report, err := VerifyBytes(stream)
	if err != nil {
		t.Fatalf("VerifyBytes failed: %v", err)
	}
	if report.PDUs != 1 || report.Messages != 2 || report.TLVs != 3 || report.Bytes != int64(len(stream)) {
		t.Fatalf("unexpected report: %+v", report)
	}
	messages, err := DecodeBytes(stream)
	if err != nil || len(messages) != 2 {
		t.Fatalf("DecodeBytes returned %d messages, err=%v", len(messages), err)
	}

	corrupt := append([]byte(nil), stream...)
	corrupt[13] = 100
	report, err = VerifyBytes(corrupt)
	if !errors.Is(err, ErrBadMessageLength) {
		t.Fatalf("corrupt verify error = %v", err)
	}
	if report == nil {
		t.Fatal("expected partial report")
	}

	for _, chunkSize := range []int{1, 2, 3, 5, 8, 16} {
		corruptChunked := append([]byte(nil), stream...)
		corruptChunked[13] = 100
		decoder := NewDecoder(&chunkReader{
			data: corruptChunked,
			next: func() int { return chunkSize },
		})
		_, err := decoder.Next()
		if !errors.Is(err, ErrBadMessageLength) {
			t.Fatalf("chunk size %d: expected ErrBadMessageLength, got %v", chunkSize, err)
		}
	}

	if _, err := VerifyStream(bytes.NewReader(stream), WithUnknownPermissive()); err != nil {
		t.Fatalf("permissive verify of known sample failed: %v", err)
	}
}
