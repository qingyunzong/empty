package fix44_test

import (
	"errors"
	"fmt"
	"strconv"
	"testing"

	"prescreen.local/ps-e60d364dfe/fix44"
)

func TestCodecOptions(t *testing.T) {
	frame := mustEncode(t, sampleMessage(3))
	checksumStart := len(frame) - 7
	correctChecksum := int(fix44.Checksum(frame[:checksumStart]))
	badChecksum := append([]byte(nil), frame...)
	replacement := fmt.Sprintf("%03d", (correctChecksum+1)%256)
	copy(badChecksum[checksumStart+3:checksumStart+6], replacement)

	skipped, err := fix44.Decode(badChecksum, fix44.WithChecksumValidation(false))
	if err != nil {
		t.Fatalf("Decode with checksum validation disabled: %v", err)
	}
	declaredChecksum, err := strconv.Atoi(replacement)
	if err != nil {
		t.Fatal(err)
	}
	if skipped.Checksum != declaredChecksum {
		t.Fatalf("Checksum = %d, want declared %s", skipped.Checksum, replacement)
	}

	_, err = fix44.Decode(frame, fix44.WithMaxBodyLength(1))
	var protocolErr *fix44.ProtocolError
	if !errors.As(err, &protocolErr) || protocolErr.Code != fix44.CodeFrameTooLarge {
		t.Fatalf("WithMaxBodyLength error = %v, want CodeFrameTooLarge", err)
	}

	custom := fix44.NewMessage("D").AddString(11, "FIXT-VARIANT")
	custom.BeginString = "FIXT.1.1"
	customFrame := mustEncode(t, custom, fix44.WithBeginString("FIXT.1.1"))
	if _, err := fix44.Decode(customFrame); err == nil {
		t.Fatal("default Decode accepted unsupported BeginString")
	}
	decodedCustom := mustDecode(t, customFrame, fix44.WithBeginString("FIXT.1.1"))
	if decodedCustom.BeginString != "FIXT.1.1" {
		t.Fatalf("BeginString = %q", decodedCustom.BeginString)
	}

	stream := fix44.NewStreamDecoder(fix44.WithBeginString("FIXT.1.1"))
	if err := stream.Feed(customFrame); err != nil {
		t.Fatal(err)
	}
	if err := stream.Close(); err != nil {
		t.Fatal(err)
	}
	messages, errs := drainDecoder(t, stream)
	if len(errs) != 0 || len(messages) != 1 {
		t.Fatalf("custom BeginString stream = %d messages, %v errors", len(messages), errs)
	}
	if messages[0].BeginString != "FIXT.1.1" {
		t.Fatalf("stream BeginString = %q", messages[0].BeginString)
	}
}

func TestRecoveryDisabledAndReset(t *testing.T) {
	frame := mustEncode(t, fix44.NewMessage("D").AddString(11, "RECOVERY"))
	checksumStart := len(frame) - 7
	correctChecksum := int(fix44.Checksum(frame[:checksumStart]))
	replacement := fmt.Sprintf("%03d", (correctChecksum+1)%256)
	copy(frame[checksumStart+3:checksumStart+6], []byte(replacement))

	decoder := fix44.NewStreamDecoder(fix44.WithRecovery(false))
	if err := decoder.Feed(frame); err != nil {
		t.Fatal(err)
	}
	if err := decoder.Close(); err != nil {
		t.Fatal(err)
	}
	_, err := decoder.Next()
	var protocolErr *fix44.ProtocolError
	if !errors.As(err, &protocolErr) || protocolErr.Code != fix44.CodeChecksumMismatch {
		t.Fatalf("Next error = %v, want checksum mismatch", err)
	}
	if buffered := decoder.Buffered(); buffered != len(frame) {
		t.Fatalf("Buffered = %d with recovery disabled, want %d", buffered, len(frame))
	}

	decoder.Reset()
	if buffered := decoder.Buffered(); buffered != 0 {
		t.Fatalf("after Reset Buffered = %d, want 0", buffered)
	}
	good := mustEncode(t, fix44.NewMessage("A").AddString(11, "AFTER-RESET"))
	if err := decoder.Feed(good); err != nil {
		t.Fatal(err)
	}
	if err := decoder.Close(); err != nil {
		t.Fatal(err)
	}
	message, err := decoder.Next()
	if err != nil {
		t.Fatalf("Next after Reset: %v", err)
	}
	if value, _ := message.GetString(11); value != "AFTER-RESET" {
		t.Fatalf("tag 11 = %q", value)
	}
}

func TestMessageAccessorsAndClone(t *testing.T) {
	message := fix44.NewMessage("D").
		AddString(35, "A").
		AddInt(34, 12345).
		AddString(1, "account")

	if values := message.GetAll(35); len(values) != 2 {
		t.Fatalf("GetAll(35) count = %d, want 2", len(values))
	}
	sequence, err := message.GetInt(34)
	if err != nil || sequence != 12345 {
		t.Fatalf("GetInt(34) = %d, %v", sequence, err)
	}
	if value, ok := message.GetString(1); !ok || value != "account" {
		t.Fatalf("GetString(1) = %q, %v", value, ok)
	}

	clone := message.Clone()
	clone.Fields[0].Value[0] = 'X'
	if message.Fields[0].Value[0] != 'D' {
		t.Fatal("Clone did not isolate field bytes")
	}
	if clone == message {
		t.Fatal("Clone returned the same pointer")
	}
}
