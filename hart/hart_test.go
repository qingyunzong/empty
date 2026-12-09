package hart

import (
	"bytes"
	"errors"
	"testing"
)

func mustEncode(t testing.TB, frame Frame) []byte {
	t.Helper()
	wire, err := frame.MarshalBinary()
	if err != nil {
		t.Fatalf("MarshalBinary() error = %v", err)
	}
	return wire
}

func sampleFrames() []Frame {
	return []Frame{
		{
			Preamble:  5,
			Delimiter: ShortRequest,
			Address:   []byte{0x80},
			Command:   0,
		},
		{
			Preamble:  2,
			Delimiter: LongRequest,
			Address:   []byte{0x80, 0x12, 0x34, 0x56, 0x78},
			Command:   3,
			Data:      []byte{0x00, 0x00, 0x04},
		},
		{
			Preamble:  4,
			Delimiter: ShortResponse,
			Address:   []byte{0x80},
			Command:   0,
			Data:      []byte{0x00, 0x00, 0x7e, 0x54, 0x32, 0x10},
		},
		{
			Preamble:  20,
			Delimiter: LongResponse,
			Address:   []byte{0x86, 0xfe, 0xfe, 0x12, 0x34},
			Command:   48,
			Data:      append([]byte{0x00, 0x00}, make([]byte, 253)...),
		},
	}
}

func TestFrameRoundTrip(t *testing.T) {
	for _, want := range sampleFrames() {
		wire := mustEncode(t, want)
		got, err := ParseFrame(wire)
		if err != nil {
			t.Fatalf("ParseFrame() error = %v", err)
		}
		if got.Preamble != want.Preamble ||
			got.Delimiter != want.Delimiter ||
			got.Command != want.Command ||
			!bytes.Equal(got.Address, want.Address) ||
			!bytes.Equal(got.Data, want.Data) ||
			got.Checksum != want.ComputeChecksum() {
			t.Fatalf("round trip mismatch\ngot:  %+v\nwant: %+v", got, want)
		}

		encoded, err := got.MarshalBinary()
		if err != nil {
			t.Fatalf("decoded MarshalBinary() error = %v", err)
		}
		if !bytes.Equal(encoded, wire) {
			t.Fatalf("round trip wire mismatch\ngot:  % x\nwant: % x", encoded, wire)
		}
	}
}

func TestDefaultPreamble(t *testing.T) {
	frame := Frame{
		Preamble:  0,
		Delimiter: ShortRequest,
		Address:   []byte{0x80},
		Command:   1,
	}
	wire, err := frame.MarshalBinary()
	if err != nil {
		t.Fatalf("MarshalBinary() error = %v", err)
	}
	if len(wire) < DefaultPreamble || !bytes.Equal(wire[:DefaultPreamble], bytes.Repeat([]byte{0xFF}, DefaultPreamble)) {
		t.Fatalf("wire = % x, want five leading preambles", wire)
	}
}

func TestParseFrameValidation(t *testing.T) {
	valid := Frame{
		Preamble:  3,
		Delimiter: LongResponse,
		Address:   []byte{1, 2, 3, 4, 5},
		Command:   1,
		Data:      []byte{0, 0},
	}

	tests := []struct {
		name string
		wire []byte
		want error
		edit func([]byte)
	}{
		{name: "empty", wire: nil, want: ErrEmptyFrame},
		{name: "short preamble", want: ErrInvalidPreamble, edit: func(w []byte) { w[0] = 0x01 }},
		{name: "invalid delimiter", want: ErrInvalidDelimiter, edit: func(w []byte) { w[3] = 0x03 }},
		{name: "truncated", want: ErrTruncatedFrame, edit: func(w []byte) { w[len(w)-1] = 0 }},
		{name: "bad checksum", want: ErrInvalidChecksum, edit: func(w []byte) { w[len(w)-1] ^= 0x01 }},
		{name: "trailing", want: ErrTrailingBytes, edit: func(w []byte) {}},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			var wire []byte
			if tt.name != "empty" {
				wire = mustEncode(t, valid)
			}
			if tt.edit != nil {
				tt.edit(wire)
			}
			if tt.name == "truncated" {
				wire = wire[:len(wire)-1]
			}
			if tt.name == "trailing" {
				wire = append(wire, 0)
			}
			_, err := ParseFrame(wire)
			if !errors.Is(err, tt.want) {
				t.Fatalf("ParseFrame() error = %v, want %v", err, tt.want)
			}
		})
	}
}

func TestResponseByteCountFloor(t *testing.T) {
	frame := Frame{
		Preamble:  3,
		Delimiter: ShortResponse,
		Address:   []byte{0x80},
		Command:   0,
		Data:      []byte{0x00},
	}
	if _, err := frame.MarshalBinary(); !errors.Is(err, ErrInvalidByteCount) {
		t.Fatalf("MarshalBinary() error = %v, want %v", err, ErrInvalidByteCount)
	}

	wire := []byte{0xFF, 0xFF, 0xFF, byte(ShortResponse), 0x80, 0x00, 0x01, 0x00}
	wire = append(wire, wire[3]^wire[4]^wire[5]^wire[6]^wire[7])
	if _, err := ParseFrame(wire); !errors.Is(err, ErrInvalidByteCount) {
		t.Fatalf("ParseFrame() error = %v, want %v", err, ErrInvalidByteCount)
	}
}

func decodeAll(input []byte, decode func(*Decoder, byte)) ([]Frame, []error) {
	var frames []Frame
	var errs []error
	d := NewDecoder(
		func(frame Frame) { frames = append(frames, frame.Clone()) },
		func(err error) { errs = append(errs, err) },
	)
	for _, b := range input {
		decode(d, b)
	}
	return frames, errs
}

func framesEqual(a, b Frame) bool {
	return a.Preamble == b.Preamble &&
		a.Delimiter == b.Delimiter &&
		a.Command == b.Command &&
		a.Checksum == b.Checksum &&
		bytes.Equal(a.Address, b.Address) &&
		bytes.Equal(a.Data, b.Data)
}

func TestByteWiseAndChunksEquivalent(t *testing.T) {
	frames := sampleFrames()
	var input []byte
	for _, frame := range frames {
		input = append(input, 0x12, 0x34)
		input = append(input, mustEncode(t, frame)...)
	}
	input = append(input, 0x56)

	byteFrames, byteErrs := decodeAll(input, func(d *Decoder, b byte) {
		if _, err := d.DecodeByte(b); err != nil {
			t.Errorf("DecodeByte() error = %v", err)
		}
	})

	chunkSizes := []int{1, 2, 3, 5, 7, 16, 64, 256, len(input)}
	for _, chunkSize := range chunkSizes {
		var got []Frame
		var errs []error
		d := NewDecoder(
			func(frame Frame) { got = append(got, frame.Clone()) },
			func(err error) { errs = append(errs, err) },
		)

		for start := 0; start < len(input); start += chunkSize {
			end := min(start+chunkSize, len(input))
			n, err := d.Write(input[start:end])
			if err != nil || n != end-start {
				t.Fatalf("Write() = (%d, %v), want (%d, nil)", n, err, end-start)
			}
		}

		if len(got) != len(frames) || len(byteFrames) != len(frames) {
			t.Fatalf("chunk %d decoded %d frames, byte-wise %d, want %d", chunkSize, len(got), len(byteFrames), len(frames))
		}
		if len(errs) != len(byteErrs) {
			t.Fatalf("chunk %d has %d errors, byte-wise has %d", chunkSize, len(errs), len(byteErrs))
		}
		for i := range got {
			if !framesEqual(got[i], byteFrames[i]) {
				t.Fatalf("chunk %d frame %d mismatch\ngot:  %+v\nwant: %+v", chunkSize, i, got[i], byteFrames[i])
			}
		}
	}
}

func TestNoiseAndMalformedResynchronization(t *testing.T) {
	good := mustEncode(t, Frame{
		Preamble:  3,
		Delimiter: ShortResponse,
		Address:   []byte{0x80},
		Command:   1,
		Data:      []byte{0, 0, 0x42},
	})

	badChecksum := append([]byte(nil), good...)
	badChecksum[len(badChecksum)-1] ^= 0x80

	badByteCount := []byte{0xFF, 0xFF, 0xFF, byte(ShortResponse), 0x80, 0x01, 0x01}

	input := append(append(append([]byte{0x00, 0x01}, badChecksum...), badByteCount...), good...)
	var got []Frame
	var errs []error
	d := NewDecoder(
		func(frame Frame) { got = append(got, frame.Clone()) },
		func(err error) { errs = append(errs, err) },
	)
	if _, err := d.Write(input); err != nil {
		t.Fatalf("Write() error = %v", err)
	}

	if len(got) != 1 || !bytes.Equal(got[0].Data, good[7:len(good)-1]) {
		t.Fatalf("frames = %+v, want one recovered frame", got)
	}
	if len(errs) != 2 ||
		!errors.Is(errs[0], ErrInvalidChecksum) ||
		!errors.Is(errs[1], ErrInvalidByteCount) {
		t.Fatalf("errors = %v, want checksum and byte-count errors", errs)
	}
}

func TestConcurrentDecodersAreIndependent(t *testing.T) {
	wire := mustEncode(t, Frame{
		Preamble:  4,
		Delimiter: LongResponse,
		Address:   []byte{0x80, 0x11, 0x22, 0x33, 0x44},
		Command:   7,
		Data:      []byte{0, 0, 0xaa},
	})

	const workers = 8
	done := make(chan error, workers)
	for worker := 0; worker < workers; worker++ {
		go func() {
			count := 0
			d := NewDecoder(func(Frame) { count++ }, nil)
			for iteration := 0; iteration < 100; iteration++ {
				if _, err := d.Write(wire); err != nil {
					done <- err
					return
				}
			}
			if count != 100 {
				done <- errors.New("decoder lost frames")
				return
			}
			done <- nil
		}()
	}

	for worker := 0; worker < workers; worker++ {
		if err := <-done; err != nil {
			t.Fatal(err)
		}
	}
}

func TestFuzzChunking(t *testing.T) {
	frame := Frame{
		Preamble:  6,
		Delimiter: LongRequest,
		Address:   []byte{0x80, 0xab, 0xcd, 0xef, 0x01},
		Command:   35,
		Data:      []byte{1, 2, 3, 4},
	}
	wire := mustEncode(t, frame)

	for step := 1; step <= len(wire); step++ {
		frames := 0
		d := NewDecoder(func(Frame) { frames++ }, func(err error) {
			t.Errorf("unexpected decoder error: %v", err)
		})

		for start := 0; start < len(wire); start += step {
			end := min(start+step, len(wire))
			if _, err := d.Write(wire[start:end]); err != nil {
				t.Fatalf("step %d Write() error = %v", step, err)
			}
		}
		if frames != 1 {
			t.Fatalf("step %d decoded %d frames, want 1", step, frames)
		}
	}
}

func BenchmarkDecoderShortFrame(b *testing.B) {
	wire := mustEncode(b, Frame{
		Preamble:  5,
		Delimiter: ShortResponse,
		Address:   []byte{0x80},
		Command:   1,
		Data:      []byte{0, 0, 0x42},
	})
	d := NewDecoder(func(Frame) {}, nil)
	b.ReportAllocs()
	b.SetBytes(int64(len(wire)))
	b.ResetTimer()

	for i := 0; i < b.N; i++ {
		if _, err := d.Write(wire); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkEncoderShortFrame(b *testing.B) {
	frame := Frame{
		Preamble:  5,
		Delimiter: ShortResponse,
		Address:   []byte{0x80},
		Command:   1,
		Data:      []byte{0, 0, 0x42},
	}
	b.ReportAllocs()
	b.ResetTimer()

	for i := 0; i < b.N; i++ {
		if _, err := frame.MarshalBinary(); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkEncoderReusedBuffer(b *testing.B) {
	frame := Frame{
		Preamble:  5,
		Delimiter: ShortResponse,
		Address:   []byte{0x80},
		Command:   1,
		Data:      []byte{0, 0, 0x42},
	}
	buf := make([]byte, 0, MaxEncodedSize)
	b.ReportAllocs()
	b.ResetTimer()

	for i := 0; i < b.N; i++ {
		var err error
		buf, err = frame.MarshalBinaryTo(buf[:0])
		if err != nil {
			b.Fatal(err)
		}
	}
}
