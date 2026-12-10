package ptpv2_test

import (
	"bytes"
	"errors"
	"testing"

	"prescreen.local/ps-c827910a5b/ptpv2"
)

func TestOddTLVPolicyRoundTripAndDefaultRejection(t *testing.T) {
	oddFrame := oddTLVFixture(t)

	message, err := ptpv2.DecodeMessage(oddFrame, ptpv2.WithOddTLVAllowed())
	if err != nil {
		t.Fatalf("WithOddTLVAllowed rejected odd TLV: %v", err)
	}
	if len(message.TLVs) != 1 || len(message.TLVs[0].Value) != 1 {
		t.Fatalf("unexpected TLVs: %+v", message.TLVs)
	}

	size, err := ptpv2.MessageEncodedSize(message, ptpv2.WithOddTLVAllowed())
	if err != nil {
		t.Fatalf("MessageEncodedSize: %v", err)
	}
	if size != len(oddFrame) {
		t.Fatalf("encoded size=%d, fixture=%d", size, len(oddFrame))
	}

	encoded, err := ptpv2.EncodeMessageWithOptions(message, ptpv2.WithOddTLVAllowed())
	if err != nil {
		t.Fatalf("EncodeMessageWithOptions: %v", err)
	}
	if !bytes.Equal(encoded, oddFrame) {
		t.Fatalf("odd TLV policy round-trip differs\nwant %x\ngot  %x", oddFrame, encoded)
	}

	_, err = ptpv2.EncodeMessage(message)
	parseErr, ok := ptpv2.AsParseError(err)
	if !ok || parseErr.Kind != ptpv2.KindTLVOddLength {
		t.Fatalf("default encoder should reject odd TLV, got %v", err)
	}
	if !errors.Is(err, ptpv2.ErrTLV) {
		t.Fatalf("odd TLV error does not wrap ErrTLV: %v", err)
	}
}

func TestStreamParseErrorUsesAbsoluteOffset(t *testing.T) {
	prefix := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageSync, 0, 1))
	oddFrame := oddTLVFixture(t)
	stream := append(append([]byte{}, prefix...), oddFrame...)

	decoder := ptpv2.MustNewStreamDecoder()
	var parseErr *ptpv2.ParseError
	for index := 0; index < len(stream); index++ {
		_, err := decoder.Feed(stream[index : index+1])
		if err != nil {
			if !errors.As(err, &parseErr) {
				t.Fatalf("non-parse error: %T %v", err, err)
			}
			break
		}
	}
	if parseErr == nil {
		t.Fatal("byte-by-byte stream did not reject odd TLV")
	}
	if parseErr.Kind != ptpv2.KindTLVOddLength {
		t.Fatalf("kind=%s, want %s", parseErr.Kind, ptpv2.KindTLVOddLength)
	}
	wantOffset := int64(len(prefix) + ptpv2.HeaderSize + ptpv2.TimestampSize)
	if parseErr.Offset != wantOffset {
		t.Fatalf("error offset=%d, want absolute TLV start %d", parseErr.Offset, wantOffset)
	}
}

func TestReaderReturnsPriorMessageBeforeParseError(t *testing.T) {
	prefix := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageSync, 0, 1))
	oddFrame := oddTLVFixture(t)
	suffix := mustEncodeMessage(t, buildSampleMessage(ptpv2.MessageFollowUp, 1, 2))
	stream := append(append(append([]byte{}, prefix...), oddFrame...), suffix...)

	reader, err := ptpv2.NewReader(bytes.NewReader(stream))
	if err != nil {
		t.Fatal(err)
	}

	message, err := reader.Next()
	if err != nil {
		t.Fatalf("first Next failed: %v", err)
	}
	if message.Header.Type != ptpv2.MessageSync {
		t.Fatalf("first message type=%s, want Sync", message.Header.Type)
	}

	_, err = reader.Next()
	var parseErr *ptpv2.ParseError
	if !errors.As(err, &parseErr) || parseErr.Kind != ptpv2.KindTLVOddLength {
		t.Fatalf("second Next error=%v, want odd TLV ParseError", err)
	}
}
