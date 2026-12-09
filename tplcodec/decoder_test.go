package tplcodec_test

import (
	"bytes"
	"errors"
	"math"
	"math/rand"
	"sync"
	"testing"

	"prescreen.local/ps-f31adaf2ed/tplcodec"
)

func newDecoder(t *testing.T) (*tplcodec.Decoder, *recordingVisitor) {
	t.Helper()
	visitor := &recordingVisitor{}
	return tplcodec.NewDecoder(testSchema(), visitor), visitor
}

func feed(t *testing.T, d *tplcodec.Decoder, chunk []byte) {
	t.Helper()
	if _, err := d.Write(chunk); err != nil {
		t.Fatalf("Write(%d bytes): unexpected error %v", len(chunk), err)
	}
}

func mutate(src []byte, off int, replacement ...byte) []byte {
	dst := append([]byte(nil), src...)
	copy(dst[off:], replacement)
	return dst
}

func u16Bytes(v uint16) []byte {
	b := make([]byte, 2)
	b[0] = byte(v)
	b[1] = byte(v >> 8)
	return b
}

func u32Bytes(v uint32) []byte {
	b := make([]byte, 4)
	b[0] = byte(v)
	b[1] = byte(v >> 8)
	b[2] = byte(v >> 16)
	b[3] = byte(v >> 24)
	return b
}

func assertDecodeError(t *testing.T, wire []byte, want error) {
	t.Helper()
	d, _ := newDecoder(t)
	feed(t, d, wire)
	if d.Next() {
		t.Fatalf("malformed frame decoded, want %v", want)
	}
	if !errors.Is(d.Err(), want) {
		t.Fatalf("want %v, got %v", want, d.Err())
	}
}

func TestRoundTripNestedGroups(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(3, 2))
	d, v := newDecoder(t)
	feed(t, d, frame)

	if !d.Next() {
		t.Fatalf("Next returned false, err=%v", d.Err())
	}
	if d.Buffered() != 0 || d.Err() != nil {
		t.Fatalf("decoder not drained: buffered=%d err=%v", d.Buffered(), d.Err())
	}
	// 4 root fields + 2 per leg + 1 per tick (3 legs x 2 ticks).
	if v.messages != 1 || v.fields != 4+3*2+3*2*1 {
		t.Fatalf("message/field callback mismatch: messages=%d fields=%d", v.messages, v.fields)
	}
	if v.groupStart != 4 || v.groupEnd != 4 || v.entries != 3+3*2 {
		t.Fatalf("group callbacks mismatch: start=%d end=%d entries=%d",
			v.groupStart, v.groupEnd, v.entries)
	}
	if v.vars != 3+2 { // per-leg Tag plus root Symbol/Venue
		t.Fatalf("var field callbacks = %d, want 5", v.vars)
	}
	if v.lastU64 != 0x1122334455667788 {
		t.Fatalf("lastU64 = %#x", v.lastU64)
	}
	if string(v.lastVar) != "NASDAQ" {
		t.Fatalf("last var = %q, want NASDAQ", string(v.lastVar))
	}
	if d.Next() {
		t.Fatal("Next must be false once the buffer is drained")
	}
	if d.Err() != nil {
		t.Fatalf("drained decoder must have no error, got %v", d.Err())
	}
}

func TestHalfPacketRecovery(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(2, 4))
	d, v := newDecoder(t)

	// Every transport shard is a single byte.
	for i := 0; i < len(frame); i++ {
		if d.Next() {
			t.Fatalf("frame completed early at byte %d", i)
		}
		if d.Err() != nil {
			t.Fatalf("unexpected error at byte %d: %v", i, d.Err())
		}
		feed(t, d, frame[i:i+1])
	}
	if !d.Next() {
		t.Fatalf("final Next failed: %v", d.Err())
	}
	if v.messages != 1 || v.entries != 2+2*4 {
		t.Fatalf("unexpected callback counts: messages=%d entries=%d", v.messages, v.entries)
	}
}

func TestRandomFragmentation(t *testing.T) {
	frames := bytes.Join([][]byte{
		buildFrame(7, 100, 1, quoteBody(1, 1)),
		buildFrame(7, 100, 2, quoteBody(5, 3)),
		buildFrame(7, 100, 3, quoteBody(0, 0)),
	}, nil)

	rng := rand.New(rand.NewSource(1))
	for iteration := 0; iteration < 25; iteration++ {
		d, v := newDecoder(t)
		stream := frames
		for len(stream) > 0 {
			chunk := rng.Intn(9) + 1
			if chunk > len(stream) {
				chunk = len(stream)
			}
			p := stream[:chunk]
			stream = stream[chunk:]
			n, err := d.Write(p)
			for errors.Is(err, tplcodec.ErrBufferFull) {
				if !d.Next() {
					t.Fatalf("drain failed: %v", d.Err())
				}
				n, err = d.Write(p[n:])
			}
			if err != nil {
				t.Fatalf("Write failed: %v", err)
			}
		}
		decoded := 0
		for d.Next() {
			decoded++
		}
		if d.Err() != nil {
			t.Fatalf("iteration %d: trailing error %v", iteration, d.Err())
		}
		if decoded != 3 || v.messages != 3 {
			t.Fatalf("iteration %d: decoded=%d messages=%d", iteration, decoded, v.messages)
		}
	}
}

func TestGarbagePrefixAndSplitPreamble(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(1, 1))
	d, v := newDecoder(t)

	// Garbage ending in the first preamble byte; the next chunk starts with
	// the second preamble byte, so the marker is split across writes.
	feed(t, d, []byte{0x00, 0x01, 0x02, tplcodec.Preamble0})
	if d.Next() {
		t.Fatal("garbage must not decode")
	}
	feed(t, d, append([]byte{tplcodec.Preamble1}, frame[2:]...))
	if !d.Next() {
		t.Fatalf("split preamble recovery failed: %v", d.Err())
	}
	if v.messages != 1 {
		t.Fatalf("messages = %d", v.messages)
	}

	// Pure garbage is compacted without losing the following frame.
	feed(t, d, []byte{0xDE, 0xAD, 0xBE, 0xEF})
	if d.Next() {
		t.Fatal("garbage decoded as frame")
	}
	if d.Err() != nil {
		t.Fatalf("sub-header garbage must wait for more bytes, got %v", d.Err())
	}
	feed(t, d, frame)
	if !d.Next() {
		t.Fatalf("resync after garbage failed: %v", d.Err())
	}
}

func TestStreamResyncsAfterBadFrame(t *testing.T) {
	good := buildFrame(7, 100, 1, quoteBody(1, 1))
	bad := buildFrame(7, 100, 1, quoteBody(1, 1))
	bad[6] = 200 // unknown template id

	d, v := newDecoder(t)
	feed(t, d, bad)
	feed(t, d, good)

	if d.Next() {
		t.Fatal("unknown-template frame must not decode")
	}
	if !errors.Is(d.Err(), tplcodec.ErrUnknownTemplate) {
		t.Fatalf("want ErrUnknownTemplate, got %v", d.Err())
	}
	if !d.Next() {
		t.Fatalf("stream did not recover: %v", d.Err())
	}
	if v.messages != 1 {
		t.Fatalf("messages = %d, want 1", v.messages)
	}
}

func TestTruncatedHeaderAndFrameLength(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(1, 1))
	cases := []struct {
		name string
		wire []byte
		want error
	}{
		{"short header", frame[:tplcodec.FrameHeaderSize-1], nil},
		{"bad preamble", mutate(frame, 0, 0x00, 0x00), tplcodec.ErrMalformedFrame},
		{"length below minimum", mutate(frame, 2, u32Bytes(4)...), tplcodec.ErrMalformedFrame},
		{"length over maximum", mutate(frame, 2, u32Bytes(tplcodec.MaxFrameSize+1)...), tplcodec.ErrFrameTooLarge},
		{"unknown schema", mutate(frame, 8, u16Bytes(99)...), tplcodec.ErrUnknownSchema},
		{"unknown template", mutate(frame, 6, u16Bytes(200)...), tplcodec.ErrUnknownTemplate},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			d, _ := newDecoder(t)
			feed(t, d, tc.wire)
			if d.Next() {
				t.Fatal("malformed input decoded as a frame")
			}
			if tc.want == nil {
				if d.Err() != nil {
					t.Fatalf("short header must wait for more bytes, got %v", d.Err())
				}
				feed(t, d, frame[len(tc.wire):])
				if !d.Next() {
					t.Fatalf("completion failed: %v", d.Err())
				}
				return
			}
			if !errors.Is(d.Err(), tc.want) {
				t.Fatalf("want %v, got %v", tc.want, d.Err())
			}
		})
	}
}

func TestRootBlockTooShort(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(1, 1))
	// Claim a body shorter than the 16-byte root block while bytes remain.
	mut := mutate(frame, 2, u32Bytes(uint32(tplcodec.FrameHeaderSize+12))...)
	assertDecodeError(t, mut, tplcodec.ErrBlockTooShort)
}

// legsDimOffset locates the Legs group dimension header inside a quote frame.
func legsDimOffset() int {
	return tplcodec.FrameHeaderSize + 16
}

func TestGroupCountOverflowBudget(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(1, 1))
	off := legsDimOffset()

	t.Run("huge count", func(t *testing.T) {
		mut := mutate(frame, off+2, u32Bytes(math.MaxUint32)...)
		assertDecodeError(t, mut, tplcodec.ErrGroupBudget)
	})
	t.Run("count beyond available bytes", func(t *testing.T) {
		mut := mutate(frame, off+2, u32Bytes(1_000_000)...)
		assertDecodeError(t, mut, tplcodec.ErrGroupBudget)
	})
	t.Run("count one above real data", func(t *testing.T) {
		mut := mutate(frame, off+2, u32Bytes(2)...) // frame carries one leg
		assertDecodeError(t, mut, tplcodec.ErrGroupBudget)
	})
	t.Run("zero count skips group", func(t *testing.T) {
		body := make([]byte, 0, 16)
		body = putU64(body, 1)
		body = putU32(body, 2)
		body = putU16(body, 3)
		body = append(body, 4, 0)
		body = append(body, dimHeader(8, 0)...)
		body = append(body, varField([]byte("X"))...)
		body = append(body, varField(nil)...)
		d, v := newDecoder(t)
		feed(t, d, buildFrame(7, 100, 1, body))
		if !d.Next() {
			t.Fatalf("zero-count group failed: %v", d.Err())
		}
		if v.groupStart != 1 || v.entries != 0 || v.vars != 2 {
			t.Fatalf("zero-count callbacks: start=%d entries=%d vars=%d",
				v.groupStart, v.entries, v.vars)
		}
	})
}

func TestEntryBlockBelowMinimum(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(1, 1))
	off := legsDimOffset()
	// Template minimum is 8 bytes; claim 2 so the lower-bound defense fires
	// before any fixed-field access.
	mut := mutate(frame, off, u16Bytes(2)...)
	assertDecodeError(t, mut, tplcodec.ErrBlockTooShort)
}

func TestTruncatedGroupDimension(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(1, 1))
	off := legsDimOffset()
	shorter := append([]byte(nil), frame[:off+3]...) // cut inside dimension header
	shorter = mutate(shorter, 2, u32Bytes(uint32(len(shorter)))...)
	d, _ := newDecoder(t)
	feed(t, d, shorter)
	if d.Next() {
		t.Fatal("truncated group header decoded")
	}
	if !errors.Is(d.Err(), tplcodec.ErrTruncatedGroup) {
		t.Fatalf("want ErrTruncatedGroup, got %v", d.Err())
	}
}

func TestVariableFieldCrossesFrame(t *testing.T) {
	frame := buildFrame(7, 100, 1, quoteBody(1, 1))

	// Symbol length prefix: frame minus its 4-byte content, the trailing
	// 8-byte Venue content and both 2-byte length prefixes.
	symbolLenOff := len(frame) - len("AAPL") - len("NASDAQ") - 2*tplcodec.VarLengthSize
	mut := mutate(frame, symbolLenOff, u16Bytes(math.MaxUint16)...)
	assertDecodeError(t, mut, tplcodec.ErrVarDataOutOfBounds)

	// The length prefix itself crosses the frame boundary.
	shorter := append([]byte(nil), frame[:symbolLenOff+1]...)
	shorter = mutate(shorter, 2, u32Bytes(uint32(len(shorter)))...)
	d, _ := newDecoder(t)
	feed(t, d, shorter)
	if d.Next() {
		t.Fatal("truncated var-length prefix decoded")
	}
	if !errors.Is(d.Err(), tplcodec.ErrVarDataOutOfBounds) {
		t.Fatalf("want ErrVarDataOutOfBounds, got %v", d.Err())
	}
}

func TestOversizedFrameWritePath(t *testing.T) {
	d, _ := newDecoder(t)
	big := make([]byte, tplcodec.MaxFrameSize+4)
	big[0], big[1] = tplcodec.Preamble0, tplcodec.Preamble1
	copy(big[2:], u32Bytes(tplcodec.MaxFrameSize+1))
	n, err := d.Write(big)
	if !errors.Is(err, tplcodec.ErrFrameTooLarge) {
		t.Fatalf("want ErrFrameTooLarge, got n=%d err=%v", n, err)
	}
}

func TestBufferFullRequiresDrain(t *testing.T) {
	d, v := newDecoder(t)

	// Fill the fixed buffer exactly with a maximum-size frame.
	filler := make([]byte, tplcodec.MaxFrameSize)
	filler[0], filler[1] = tplcodec.Preamble0, tplcodec.Preamble1
	copy(filler[2:], u32Bytes(tplcodec.MaxFrameSize))
	filler[6], filler[8] = 200, 7 // unknown template, valid frame framing
	feed(t, d, filler)

	// The buffer is saturated; a further write must be rejected with
	// ErrBufferFull and the same chunk must succeed after draining.
	second := buildFrame(7, 100, 1, quoteBody(1, 1))
	n, err := d.Write(second)
	if !errors.Is(err, tplcodec.ErrBufferFull) || n != 0 {
		t.Fatalf("want ErrBufferFull with n=0, got n=%d err=%v", n, err)
	}
	if !d.Next() {
		if !errors.Is(d.Err(), tplcodec.ErrUnknownTemplate) {
			t.Fatalf("drain want unknown template, got %v", d.Err())
		}
	}
	if _, err := d.Write(second); err != nil {
		t.Fatalf("retry after drain failed: %v", err)
	}
	if !d.Next() {
		t.Fatalf("second frame failed: %v", d.Err())
	}
	if v.messages != 1 {
		t.Fatalf("messages = %d, want 1", v.messages)
	}
}

func TestSchemaRejectsInvalidSpecs(t *testing.T) {
	cases := []struct {
		name string
		tpl  tplcodec.Template
	}{
		{"bad id", tplcodec.Template{ID: 0, BlockLength: 1}},
		{"field outside block", tplcodec.Template{
			ID: 1, BlockLength: 2,
			Fields: []tplcodec.FieldSpec{{ID: 1, Offset: 1, Type: tplcodec.TypeU16}},
		}},
		{"raw without size", tplcodec.Template{
			ID: 1, BlockLength: 4,
			Fields: []tplcodec.FieldSpec{{ID: 1, Offset: 0, Type: tplcodec.TypeRaw}},
		}},
		{"duplicate field id", tplcodec.Template{
			ID: 1, BlockLength: 4,
			Fields: []tplcodec.FieldSpec{
				{ID: 1, Offset: 0, Type: tplcodec.TypeU16},
				{ID: 1, Offset: 2, Type: tplcodec.TypeU16},
			},
		}},
		{"group block mismatch", tplcodec.Template{
			ID: 1, BlockLength: 0,
			Groups: []tplcodec.GroupSpec{{
				ID: 2, BlockLength: 2,
				Fields: []tplcodec.FieldSpec{{ID: 3, Offset: 0, Type: tplcodec.TypeU32}},
			}},
		}},
		{"duplicate var id", tplcodec.Template{
			ID:        1,
			VarFields: []tplcodec.VarFieldSpec{{ID: 9}, {ID: 9}},
		}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			schema := tplcodec.NewSchema(1)
			if err := schema.Register(tc.tpl); !errors.Is(err, tplcodec.ErrInvalidSchema) {
				t.Fatalf("want ErrInvalidSchema, got %v", err)
			}
		})
	}

	// A deeply nested group chain is rejected at registration time.
	deep := tplcodec.GroupSpec{ID: 2, BlockLength: 1,
		Fields: []tplcodec.FieldSpec{{ID: 3, Offset: 0, Type: tplcodec.TypeU8}}}
	root := deep
	for i := 0; i < tplcodec.MaxGroupDepth; i++ {
		root = tplcodec.GroupSpec{ID: 10 + i, BlockLength: 1, Groups: []tplcodec.GroupSpec{root}}
	}
	schema := tplcodec.NewSchema(1)
	err := schema.Register(tplcodec.Template{ID: 50, Groups: []tplcodec.GroupSpec{root}})
	if !errors.Is(err, tplcodec.ErrInvalidSchema) {
		t.Fatalf("deep nesting: want ErrInvalidSchema, got %v", err)
	}
}

func TestConcurrentDecodersShareSchema(t *testing.T) {
	schema := testSchema()
	frame := buildFrame(7, 100, 1, quoteBody(4, 3))

	var wg sync.WaitGroup
	for worker := 0; worker < 8; worker++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			visitor := &recordingVisitor{}
			d := tplcodec.NewDecoder(schema, visitor)
			for round := 0; round < 200; round++ {
				for off := 0; off < len(frame); {
					step := 7
					if off+step > len(frame) {
						step = len(frame) - off
					}
					n, err := d.Write(frame[off : off+step])
					for errors.Is(err, tplcodec.ErrBufferFull) {
						if !d.Next() {
							t.Errorf("drain: %v", d.Err())
							return
						}
						n, err = d.Write(frame[off+n:])
					}
					if err != nil {
						t.Errorf("write: %v", err)
						return
					}
					off += n
				}
				if !d.Next() {
					t.Errorf("decode: %v", d.Err())
					return
				}
			}
			if visitor.messages != 200 {
				t.Errorf("messages = %d, want 200", visitor.messages)
			}
		}()
	}
	wg.Wait()
}
