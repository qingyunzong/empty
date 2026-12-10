package modbustcp

import (
	"bufio"
	"bytes"
	"errors"
	"sync"
	"testing"
)

func TestParseADUAndRoundTrip(t *testing.T) {
	raw := []byte{0x12, 0x34, 0, 0, 0, 3, 0x11, FunctionReadCoils, 0x01}
	adu, err := ParseADU(raw)
	if err != nil {
		t.Fatalf("ParseADU returned error: %v", err)
	}
	if adu.TransactionID != 0x1234 || adu.UnitID != 0x11 || adu.PDULength != 2 || adu.FunctionCode() != FunctionReadCoils {
		t.Fatalf("unexpected ADU: %+v", adu)
	}

	marshaled, err := adu.Marshal()
	if err != nil {
		t.Fatalf("Marshal returned error: %v", err)
	}
	if !bytes.Equal(marshaled, raw) {
		t.Fatalf("round trip mismatch: %x want %x", marshaled, raw)
	}
}

func TestFramerStickyAndPartialFrames(t *testing.T) {
	frames := [][]byte{
		{0, 1, 0, 0, 0, 2, 1, FunctionReadHoldingRegisters},
		{0, 2, 0, 0, 0, 6, 2, FunctionReadInputRegisters, 0, 3, 0, 2},
		{0, 3, 0, 0, 0, 3, 3, FunctionReadCoils | 0x80, 2},
	}
	var stream []byte
	for _, frame := range frames {
		stream = append(stream, frame...)
	}

	framer := NewFramer()
	var got []ADU
	for _, b := range stream {
		parsed, err := framer.Feed([]byte{b})
		if err != nil {
			t.Fatalf("Feed returned error: %v", err)
		}
		got = append(got, parsed...)
	}

	if len(got) != len(frames) {
		t.Fatalf("got %d frames, want %d", len(got), len(frames))
	}
	for i, want := range frames {
		raw, err := got[i].Marshal()
		if err != nil {
			t.Fatalf("marshal frame %d: %v", i, err)
		}
		if !bytes.Equal(raw, want) {
			t.Fatalf("frame %d = %x, want %x", i, raw, want)
		}
	}
}

func TestFramerRejectsMalformedMBAP(t *testing.T) {
	tests := []struct {
		name string
		raw  []byte
		want error
	}{
		{name: "protocol", raw: []byte{0, 1, 0, 1, 0, 2, 1, 1}, want: ErrProtocolID},
		{name: "length one", raw: []byte{0, 1, 0, 0, 0, 1, 1}, want: ErrLengthRange},
		{name: "length 256", raw: []byte{0, 1, 0, 0, 1, 0, 1}, want: ErrLengthRange},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			framer := NewFramer()
			if _, err := framer.Feed(tt.raw); !errors.Is(err, tt.want) {
				t.Fatalf("Feed error = %v, want %v", err, tt.want)
			}
			if _, err := framer.Feed(nil); !errors.Is(err, tt.want) {
				t.Fatalf("sticky error = %v, want %v", err, tt.want)
			}
			framer.Reset()
			if err := framer.Err(); err != nil {
				t.Fatalf("Reset did not clear error: %v", err)
			}
		})
	}
}

func TestFramerConcurrent(t *testing.T) {
	framer := NewFramer()
	var wg sync.WaitGroup
	for i := 0; i < 32; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := 0; j < 100; j++ {
				_, _ = framer.Feed([]byte{0, 1, 0, 0, 0, 2, 1, FunctionReadCoils})
				_ = framer.Err()
			}
		}()
	}
	wg.Wait()
}

func TestFramerPendingCapacityLimit(t *testing.T) {
	framer := NewFramer()
	partial := make([]byte, MaxADULength+1)
	partial[4], partial[5] = 0xff, 0xff
	if _, err := framer.Feed(partial); !errors.Is(err, ErrLengthRange) {
		t.Fatalf("Feed error = %v, want %v", err, ErrLengthRange)
	}
}

func TestScanADUAtEOF(t *testing.T) {
	advance, token, err := ScanADU([]byte{0, 1, 0, 0, 0, 2, 1}, true)
	if !errors.Is(err, ErrTruncated) || advance != 7 || token != nil {
		t.Fatalf("ScanADU = (%d, %x, %v), want truncated", advance, token, err)
	}

	raw := []byte{0, 1, 0, 0, 0, 2, 1, FunctionReadCoils}
	advance, token, err = ScanADU(raw, false)
	if err != nil || advance != len(raw) || !bytes.Equal(token, raw) {
		t.Fatalf("ScanADU = (%d, %x, %v)", advance, token, err)
	}
}

func FuzzFramerNoPanic(f *testing.F) {
	seeds := [][]byte{
		{0, 1, 0, 0, 0, 2, 1, FunctionReadCoils},
		{0, 1, 0, 1, 0, 2, 1, FunctionReadCoils},
		{0, 1, 0, 0, 1, 0, 1, FunctionReadCoils},
		{0, 1, 0, 0, 0, 5, 1, FunctionWriteMultipleRegisters, 0, 1, 0, 1},
	}
	for _, seed := range seeds {
		f.Add(seed)
	}

	f.Fuzz(func(t *testing.T, input []byte) {
		framer := NewFramer()
		for i := 0; i < len(input); i++ {
			_, _ = framer.Feed(input[i : i+1])
			_, _, _ = SplitADU(input[i:])
			_, _, _ = ScanADU(input[i:], false)
		}
		_, _, _ = ScanADU(input, true)

		scanner := bufio.NewScanner(bytes.NewReader(input))
		scanner.Buffer(make([]byte, MaxADULength), MaxADULength)
		scanner.Split(ScanADU)
		for scanner.Scan() {
			_, _ = ParseADU(scanner.Bytes())
		}
		_ = scanner.Err()
	})
}
