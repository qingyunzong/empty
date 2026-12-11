package ccsds_test

import (
	"bytes"
	"errors"
	"io"
	"reflect"
	"testing"

	"prescreen.local/ps-1e74f9fd1f/ccsds"
)

func TestDecodeMessagesConvenienceAndReset(t *testing.T) {
	packets := goldenPackets()
	wire := mustEncode(t, packets...)
	want := goldenMessages(packets)

	messages, err := ccsds.DecodeMessages(bytes.NewReader(wire))
	if err != nil {
		t.Fatalf("DecodeMessages: %v", err)
	}
	if !reflect.DeepEqual(messages, want) {
		t.Fatal("DecodeMessages sequence differs from Stream result")
	}

	reassembler := ccsds.NewReassembler()
	if _, err := reassembler.Push(wirePacket(70, ccsds.FlagsFirst, 1, false, "open")); err != nil {
		t.Fatal(err)
	}
	if reassembler.ActiveAPIDs() != 1 || reassembler.PendingBytes() != 4 {
		t.Fatalf("unexpected accounting before reset: active=%d pending=%d",
			reassembler.ActiveAPIDs(), reassembler.PendingBytes())
	}
	reassembler.ResetAPID(70)
	if reassembler.ActiveAPIDs() != 0 || reassembler.PendingBytes() != 0 {
		t.Fatal("ResetAPID did not clear transfer")
	}
	if _, err := reassembler.Push(wirePacket(70, ccsds.FlagsFirst, 1, false, "again")); err != nil {
		t.Fatalf("sequence history was not reset: %v", err)
	}

	reassembler.Reset()
	if reassembler.ActiveAPIDs() != 0 || reassembler.PendingBytes() != 0 {
		t.Fatal("Reset did not clear reassembler state")
	}
}

func TestStreamAccessorsAndFeedAlias(t *testing.T) {
	stream := ccsds.NewStream(bytes.NewReader(nil))
	if stream.Decoder() == nil || stream.Reassembler() == nil {
		t.Fatal("Stream accessors returned nil")
	}

	reassembler := ccsds.NewReassembler()
	packet := wirePacket(80, ccsds.FlagsUnsegmented, 1, false, "alias")
	message, err := reassembler.Feed(packet)
	if err != nil || message == nil || string(message.Data) != "alias" {
		t.Fatalf("Feed alias = %+v, %v", message, err)
	}
}

func TestConfigurationValidation(t *testing.T) {
	if _, err := ccsds.NewDecoderWithConfig(nil, ccsds.DefaultConfig()); !errors.Is(err, ccsds.ErrInvalidConfig) {
		t.Fatalf("nil reader error = %v", err)
	}
	if _, err := ccsds.NewEncoderWithConfig(nil, ccsds.DefaultConfig()); !errors.Is(err, ccsds.ErrInvalidConfig) {
		t.Fatalf("nil writer error = %v", err)
	}

	invalid := ccsds.Config{MaxDataFieldSize: -1}
	if _, err := ccsds.NewDecoderWithConfig(bytes.NewReader(nil), invalid); !errors.Is(err, ccsds.ErrInvalidConfig) {
		t.Fatalf("invalid decoder config error = %v", err)
	}

	invalidBudget := ccsds.Config{MaxMessageSize: 2, MaxPendingBytes: 1}
	if _, err := ccsds.NewReassemblerWithConfig(invalidBudget); !errors.Is(err, ccsds.ErrInvalidConfig) {
		t.Fatalf("invalid budget config error = %v", err)
	}

	cfg := ccsds.DefaultConfig()
	if cfg.MaxPendingBytes+cfg.MaxMessageSize > ccsds.MaxWorkingMemoryBudget {
		t.Fatalf("default payload copy peak %d exceeds budget %d",
			cfg.MaxPendingBytes+cfg.MaxMessageSize, ccsds.MaxWorkingMemoryBudget)
	}
	if cfg.MaxPendingBytes+ccsds.MaxDataFieldSize > ccsds.MaxWorkingMemoryBudget {
		t.Fatalf("pending budget plus maximum wire frame exceeds %d bytes",
			ccsds.MaxWorkingMemoryBudget)
	}
}

func TestDecoderReturnsCleanEOFForNoBytes(t *testing.T) {
	decoder := ccsds.NewDecoder(bytes.NewReader(nil))
	if _, err := decoder.Decode(); !errors.Is(err, io.EOF) {
		t.Fatalf("Decode error = %v, want io.EOF", err)
	}
}
