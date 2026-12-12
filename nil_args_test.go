package tracebatch

import (
	"errors"
	"testing"
)

func TestNilArgumentsReturnErrors(t *testing.T) {
	batch := richBatch()
	if err := EncodeTo(nil, batch); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("EncodeTo(nil) error = %v", err)
	}

	encoder := NewEncoder(nil)
	if err := encoder.EncodeBatch(batch); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("Encoder.EncodeBatch(nil writer) error = %v", err)
	}
	if err := encoder.EncodeSpan(&batch.Spans[0]); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("Encoder.EncodeSpan(nil writer) error = %v", err)
	}
	if err := encoder.Flush(); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("Encoder.Flush(nil writer) error = %v", err)
	}

	if _, err := NewDecoder(nil).DecodeBatch(); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("Decoder.DecodeBatch(nil reader) error = %v", err)
	}
	if _, err := NewDecoder(nil).NextSpan(); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("Decoder.NextSpan(nil reader) error = %v", err)
	}
	if err := ValidateBatch(nil); !errors.Is(err, ErrInvalidArgument) {
		t.Fatalf("ValidateBatch(nil) error = %v", err)
	}
}
