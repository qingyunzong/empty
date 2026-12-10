package rsocket

import (
	"bytes"
	"errors"
	"testing"
)

func TestFragmentAndReassembleEquivalence(t *testing.T) {
	original := NewPayloadFrame(
		42,
		FlagNext|FlagComplete,
		[]byte("fragment-metadata"),
		bytes.Repeat([]byte("0123456789ABCDEF"), 64),
	)
	const maxRSocketFrame = 56

	fragments, err := FragmentFrame(original, maxRSocketFrame)
	if err != nil {
		t.Fatal(err)
	}
	if len(fragments) < 3 {
		t.Fatalf("expected multiple fragments, got %d", len(fragments))
	}

	var wire []byte
	for index, fragment := range fragments {
		raw, err := fragment.Encode()
		if err != nil {
			t.Fatalf("fragment %d encode: %v", index, err)
		}
		if len(raw) > maxRSocketFrame {
			t.Fatalf("fragment %d raw length %d exceeds %d", index, len(raw), maxRSocketFrame)
		}
		if index < len(fragments)-1 && fragment.Flags&FlagFollow == 0 {
			t.Fatalf("fragment %d missing FOLLOW", index)
		}
		if index == len(fragments)-1 && fragment.Flags&FlagFollow != 0 {
			t.Fatal("final fragment still has FOLLOW")
		}
		wire = append(wire, mustEncodeTCP(t, fragment)...)
	}

	plans := chunkPlans(wire)
	for name, chunks := range plans {
		t.Run(name, func(t *testing.T) {
			session := NewSession(DefaultConfig())
			var messages []*Frame
			for _, chunk := range chunks {
				_, got, err := session.Feed(chunk)
				if err != nil {
					t.Fatalf("session feed: %v", err)
				}
				messages = append(messages, got...)
			}
			if err := session.Finish(); err != nil {
				t.Fatalf("session finish: %v", err)
			}
			if len(messages) != 1 {
				t.Fatalf("expected one reassembled message, got %d", len(messages))
			}
			got := messages[0]
			if got.Type != original.Type || got.StreamID != original.StreamID {
				t.Fatalf("identity = %s/%d, want %s/%d", got.Type, got.StreamID, original.Type, original.StreamID)
			}
			if got.Flags != original.Flags {
				t.Fatalf("flags = 0x%04X, want 0x%04X", uint16(got.Flags), uint16(original.Flags))
			}
			if !bytes.Equal(got.Metadata, original.Metadata) {
				t.Fatalf("metadata mismatch: %q vs %q", got.Metadata, original.Metadata)
			}
			if !bytes.Equal(got.Data, original.Data) {
				t.Fatalf("data length = %d, want %d", len(got.Data), len(original.Data))
			}
			gotWire, err := got.EncodeTCP()
			if err != nil {
				t.Fatal(err)
			}
			wantWire := mustEncodeTCP(t, original)
			if !bytes.Equal(gotWire, wantWire) {
				t.Fatal("reassembled frame does not canonicalize to original wire bytes")
			}
		})
	}
}

func TestRequestStreamFragmentPreservesDemand(t *testing.T) {
	original := NewRequestStreamFrame(
		17, MaxDemand, []byte("md"), bytes.Repeat([]byte("stream-data-"), 40), 0,
	)
	fragments, err := FragmentFrame(original, 48)
	if err != nil {
		t.Fatal(err)
	}
	reassembler := NewReassembler(DefaultReassemblyConfig())
	var result *Frame
	for _, fragment := range fragments {
		raw := mustEncodeTCP(t, fragment)
		decoded, err := DecodeFrame(raw[LengthPrefixSize:])
		if err != nil {
			t.Fatal(err)
		}
		message, err := reassembler.Push(decoded)
		if err != nil {
			t.Fatal(err)
		}
		if message != nil {
			result = message
		}
	}
	if result == nil {
		t.Fatal("fragment sequence did not complete")
	}
	if result.Type != TypeRequestStream || result.RequestN != MaxDemand {
		t.Fatalf("reassembled request = %s demand %d", result.Type, result.RequestN)
	}
	if !bytes.Equal(result.Data, original.Data) {
		t.Fatalf("data length = %d, want %d", len(result.Data), len(original.Data))
	}
}

func TestUnclosedFragmentSequenceIsBoundedAndRejected(t *testing.T) {
	t.Run("fragment-count-limit", func(t *testing.T) {
		reassembler := NewReassembler(ReassemblyConfig{MaxMessageBytes: 1 << 20, MaxFragments: 4})
		for i := 0; i < 100; i++ {
			frame := &Frame{StreamID: 7, Type: TypePayload, Flags: FlagFollow, Data: []byte("ab")}
			message, err := reassembler.Push(frame)
			if err != nil {
				if !errors.Is(err, ErrFragmentBudget) {
					t.Fatalf("iteration %d: unexpected error %v", i, err)
				}
				if reassembler.MemoryBytes() != 0 {
					t.Fatalf("reassembler retained %d bytes after rejection", reassembler.MemoryBytes())
				}
				return
			}
			if message != nil {
				t.Fatalf("iteration %d produced completed message", i)
			}
		}
		t.Fatal("unclosed FOLLOW sequence was not rejected")
	})

	t.Run("byte-budget-limit", func(t *testing.T) {
		reassembler := NewReassembler(ReassemblyConfig{MaxMessageBytes: 8, MaxFragments: 10_000})
		for i := 0; i < 100; i++ {
			frame := &Frame{StreamID: 8, Type: TypePayload, Flags: FlagFollow, Data: []byte("abcd")}
			_, err := reassembler.Push(frame)
			if err != nil {
				if !errors.Is(err, ErrFragmentBudget) {
					t.Fatalf("iteration %d: unexpected error %v", i, err)
				}
				return
			}
		}
		t.Fatal("byte-budget sequence was not rejected")
	})

	t.Run("finish-reports-open-sequence", func(t *testing.T) {
		reassembler := NewReassembler(DefaultReassemblyConfig())
		for _, data := range [][]byte{[]byte("one"), []byte("two")} {
			_, err := reassembler.Push(&Frame{StreamID: 9, Type: TypePayload, Flags: FlagFollow, Data: data})
			if err != nil {
				t.Fatal(err)
			}
		}
		if err := reassembler.Finish(); !errors.Is(err, ErrFragmentUnclosed) {
			t.Fatalf("Finish error = %v, want ErrFragmentUnclosed", err)
		}
	})
}

func TestManyFollowFramesDoNotGrowDecoderBuffer(t *testing.T) {
	decoder := NewDecoder(DefaultConfig())
	var wire []byte
	for i := 0; i < 1000; i++ {
		wire = append(wire, mustEncodeTCP(t, &Frame{
			StreamID: 3,
			Type:     TypePayload,
			Flags:    FlagFollow,
			Data:     []byte("fragment"),
		})...)
	}
	frames, err := decoder.Feed(wire)
	if err != nil {
		t.Fatal(err)
	}
	if len(frames) != 1000 {
		t.Fatalf("decoded %d frames, want 1000", len(frames))
	}
	if decoder.MemoryBytes() != 0 {
		t.Fatalf("decoder retained %d bytes after complete chunk", decoder.MemoryBytes())
	}
}

func TestSessionMemoryBudgetIsEnforced(t *testing.T) {
	cfg := Config{
		MaxMemory:           64 << 10,
		MaxFrameLength:      1 << 16,
		MaxReassembledBytes: 32 << 10,
		MaxFragments:        10_000,
	}
	session := NewSession(cfg)

	for i := 0; i < 10_000; i++ {
		frame := &Frame{
			StreamID: 1,
			Type:     TypePayload,
			Flags:    FlagFollow,
			Data:     make([]byte, 64),
		}
		_, _, err := session.Feed(mustEncodeTCP(t, frame))
		if err != nil {
			if !errors.Is(err, ErrFragmentBudget) {
				t.Fatalf("iteration %d: unexpected error %v", i, err)
			}
			if retained := session.MemoryBytes(); retained > cfg.MaxReassembledBytes {
				t.Fatalf("session retained %d bytes after rejection, budget %d", retained, cfg.MaxReassembledBytes)
			}
			return
		}
		if retained := session.MemoryBytes(); retained > cfg.MaxReassembledBytes {
			t.Fatalf("session retained %d bytes, budget %d", retained, cfg.MaxReassembledBytes)
		}
	}
	t.Fatal("memory-budget fragment sequence was not rejected")
}
