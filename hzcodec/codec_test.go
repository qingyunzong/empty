package hzcodec

import (
	"bytes"
	"errors"
	"testing"
)

func rawFrame(flags uint16, content []byte) []byte {
	f := Frame{Flags: flags, Content: content}
	b, err := EncodeMessage(Message{f})
	if err != nil {
		panic(err)
	}
	return b
}

// rawFrameBytes builds a frame without any validation, allowing malformed
// wire data to be constructed on purpose.
func rawFrameBytes(declaredLen uint32, flags uint16, content []byte) []byte {
	var h [HeaderLen]byte
	put := bytes.NewBuffer(h[:0])
	put.WriteByte(byte(declaredLen >> 24))
	put.WriteByte(byte(declaredLen >> 16))
	put.WriteByte(byte(declaredLen >> 8))
	put.WriteByte(byte(declaredLen))
	put.WriteByte(byte(flags >> 8))
	put.WriteByte(byte(flags))
	put.Write(content)
	return put.Bytes()
}

func TestFrameTypesAndRoundTrip(t *testing.T) {
	msgs := []Message{
		{NewFrame(FlagUnfragmented|FlagFinal, []byte("single"))},
		{
			NewFrame(FlagUnfragmented, []byte("init")),
			NewFrame(0, []byte("payload-1")),
			NewFrame(FlagFinal, []byte("payload-final")),
		},
		{
			NewFrame(FlagUnfragmented, []byte("init")),
			BeginFrame(),
			NewFrame(0, []byte("nested")),
			BeginFrame(),
			NewFrame(0, []byte("deep")),
			EndFrame(),
			EndFrame(),
			NewFrame(FlagFinal, []byte("done")),
		},
		{
			NewFrame(0, []byte("frag-a")),
			NewFrame(0, []byte("frag-b")),
			NewFrame(FlagFinal, []byte("frag-c")),
		},
	}

	var stream []byte
	for _, m := range msgs {
		b, err := EncodeMessage(m)
		if err != nil {
			t.Fatalf("encode: %v", err)
		}
		stream = append(stream, b...)
	}

	d, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	got, n, err := d.Write(stream)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	if n != len(stream) {
		t.Fatalf("consumed %d of %d", n, len(stream))
	}
	if len(got) != len(msgs) {
		t.Fatalf("messages: got %d want %d", len(got), len(msgs))
	}
	for i, want := range msgs {
		assertMessageEqual(t, got[i], want)
		if re, err := EncodeMessage(got[i]); err != nil || !bytes.Equal(re, mustEncode(t, want)) {
			t.Fatalf("round trip mismatch at %d: %v", i, err)
		}
	}
	if err := d.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
}

func mustEncode(t *testing.T, m Message) []byte {
	t.Helper()
	b, err := EncodeMessage(m)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func assertMessageEqual(t *testing.T, got, want Message) {
	t.Helper()
	if len(got) != len(want) {
		t.Fatalf("frame count %d want %d", len(got), len(want))
	}
	for i := range want {
		if got[i].Flags != want[i].Flags {
			t.Fatalf("frame %d flags %#x want %#x", i, got[i].Flags, want[i].Flags)
		}
		if !bytes.Equal(got[i].Content, want[i].Content) {
			t.Fatalf("frame %d content mismatch", i)
		}
	}
}

type malformedCase struct {
	name     string
	stream   []byte
	want     error
	wantOff  int64
	closeErr bool
}

func TestMalformedAdversarial(t *testing.T) {
	cases := []malformedCase{
		{
			name:    "length below header",
			stream:  rawFrameBytes(5, FlagUnfragmented|FlagFinal, []byte("x")),
			want:    ErrFrameLength,
			wantOff: 0,
		},
		{
			name:    "length zero",
			stream:  rawFrameBytes(0, 0, nil),
			want:    ErrFrameLength,
			wantOff: 0,
		},
		{
			name:    "declared length beyond limit",
			stream:  rawFrameBytes(uint32(DefaultMaxMessageSize)+1, FlagUnfragmented|FlagFinal, []byte("x")),
			want:    ErrFrameLength,
			wantOff: 0,
		},
		{
			name:    "unknown flag bit",
			stream:  rawFrameBytes(7, 0x8000|FlagUnfragmented|FlagFinal, []byte("x")),
			want:    ErrFlags,
			wantOff: 0,
		},
		{
			name:    "begin with payload",
			stream:  rawFrameBytes(7, FlagBegin, []byte("x")),
			want:    ErrEmptyFrame,
			wantOff: 0,
		},
		{
			name:    "end with payload",
			stream:  rawFrameBytes(7, FlagEnd, []byte("x")),
			want:    ErrEmptyFrame,
			wantOff: 0,
		},
		{
			name:    "begin combined with final",
			stream:  rawFrameBytes(HeaderLen, FlagBegin|FlagFinal, nil),
			want:    ErrEmptyFrame,
			wantOff: 0,
		},
		{
			name:    "begin combined with end",
			stream:  rawFrameBytes(HeaderLen, FlagBegin|FlagEnd, nil),
			want:    ErrEmptyFrame,
			wantOff: 0,
		},
		{
			name:    "empty content frame",
			stream:  rawFrameBytes(HeaderLen, FlagFinal, nil),
			want:    ErrEmptyFrame,
			wantOff: 0,
		},
		{
			name: "unmatched end",
			stream: concat(
				rawFrameBytes(HeaderLen, FlagEnd, nil),
			),
			want:    ErrGroup,
			wantOff: 0,
		},
		{
			name: "unclosed group at final",
			stream: concat(
				rawFrameBytes(HeaderLen, FlagBegin, nil),
				rawFrameBytes(7, FlagFinal, []byte("x")),
			),
			want:    ErrGroup,
			wantOff: HeaderLen,
		},
		{
			name: "unfragmented on second frame",
			stream: concat(
				rawFrameBytes(7, FlagUnfragmented, []byte("a")),
				rawFrameBytes(7, FlagUnfragmented|FlagFinal, []byte("b")),
			),
			want:    ErrFlags,
			wantOff: 7,
		},
		{
			name: "message without final",
			stream: concat(
				rawFrameBytes(7, FlagUnfragmented, []byte("a")),
				rawFrameBytes(7, 0, []byte("b")),
			),
			closeErr: true,
			want:     ErrTruncated,
			wantOff:  0,
		},
		{
			name:     "truncated header",
			stream:   []byte{0, 0, 0, 7, 0},
			closeErr: true,
			want:     ErrTruncated,
			wantOff:  0,
		},
		{
			name: "truncated content",
			stream: concat(
				rawFrameBytes(10, FlagUnfragmented|FlagFinal, []byte("ab"))[:8],
			),
			closeErr: true,
			want:     ErrTruncated,
			wantOff:  0,
		},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			d, _ := NewDecoder()
			msgs, n, err := d.Write(tc.stream)
			if tc.closeErr {
				if err != nil {
					t.Fatalf("unexpected write error: %v", err)
				}
				if len(msgs) != 0 {
					t.Fatalf("unexpected messages: %d", len(msgs))
				}
				err = d.Close()
			}
			if !errors.Is(err, tc.want) {
				t.Fatalf("err = %v, want %v", err, tc.want)
			}
			var pe *Error
			if !errors.As(err, &pe) {
				t.Fatalf("error is not *Error: %T", err)
			}
			if tc.wantOff != 0 && pe.Offset != tc.wantOff {
				t.Fatalf("offset = %d want %d", pe.Offset, tc.wantOff)
			}
			if !tc.closeErr && n != int(tc.wantOff) {
				t.Fatalf("accepted bytes = %d want %d", n, tc.wantOff)
			}
			// Poisoned decoder keeps rejecting.
			if _, _, err2 := d.Write([]byte{0}); !errors.Is(err2, tc.want) {
				t.Fatalf("post-error write err = %v want %v", err2, tc.want)
			}
			if err2 := d.Close(); !errors.Is(err2, tc.want) {
				t.Fatalf("post-error close err = %v want %v", err2, tc.want)
			}
		})
	}
}

func TestDepthLimit(t *testing.T) {
	d, err := NewDecoder(WithMaxDepth(3))
	if err != nil {
		t.Fatal(err)
	}
	var stream []byte
	for i := 0; i < 4; i++ {
		stream = append(stream, rawFrameBytes(HeaderLen, FlagBegin, nil)...)
	}
	stream = append(stream, rawFrameBytes(7, FlagFinal, []byte("x"))...)

	_, _, err = d.Write(stream)
	if !errors.Is(err, ErrDepth) {
		t.Fatalf("err = %v want ErrDepth", err)
	}
	var pe *Error
	if !errors.As(err, &pe) || pe.Offset != 18 {
		t.Fatalf("depth error offset = %v want 18", pe)
	}
}

func TestMessageSizeLimit(t *testing.T) {
	const max = 64
	d, err := NewDecoder(WithMaxMessageSize(max))
	if err != nil {
		t.Fatal(err)
	}
	// Two frames each 40 bytes: the first fits, the combined message exceeds.
	stream := concat(
		rawFrameBytes(40, FlagUnfragmented, make([]byte, 34)),
		rawFrameBytes(40, FlagFinal, make([]byte, 34)),
	)
	_, n, err := d.Write(stream)
	if !errors.Is(err, ErrMessageSize) {
		t.Fatalf("err = %v want ErrMessageSize", err)
	}
	if n != 40 {
		t.Fatalf("accepted %d want 40 (reject at second frame header)", n)
	}
}

func TestEncoderRejectsInvalidMessages(t *testing.T) {
	bad := []Message{
		nil,
		{},
		{BeginFrame()},
		{EndFrame()},
		{NewFrame(FlagFinal, nil)},
		{NewFrame(FlagUnfragmented, []byte("a")), NewFrame(FlagUnfragmented|FlagFinal, []byte("b"))},
		{NewFrame(0, []byte("a")), NewFrame(0, []byte("b"))}, // no final
		{BeginFrame(), NewFrame(FlagFinal, []byte("x"))},     // unclosed group
		{NewFrame(FlagFinal, []byte("x")), NewFrame(0, []byte("y"))},
		{NewFrame(0x8000|FlagFinal, []byte("x"))},
	}
	for i, m := range bad {
		if _, err := EncodeMessage(m); err == nil {
			t.Fatalf("case %d: expected error", i)
		} else if !errors.Is(err, ErrMessage) && !errors.Is(err, ErrFlags) &&
			!errors.Is(err, ErrGroup) && !errors.Is(err, ErrEmptyFrame) {
			t.Fatalf("case %d: unexpected sentinel %v", i, err)
		}
	}
}

func TestStreamEncoder(t *testing.T) {
	var buf bytes.Buffer
	enc, err := NewStreamEncoder(&buf)
	if err != nil {
		t.Fatal(err)
	}
	m := Message{NewFrame(FlagUnfragmented|FlagFinal, []byte("hello"))}
	if err := enc.WriteMessage(m); err != nil {
		t.Fatal(err)
	}
	d, _ := NewDecoder()
	got, _, err := d.Write(buf.Bytes())
	if err != nil || len(got) != 1 {
		t.Fatalf("decode round trip: %v %d", err, len(got))
	}
	assertMessageEqual(t, got[0], m)
}

func TestEncodeIntoReusesBuffer(t *testing.T) {
	dst := make([]byte, 0, 128)
	orig := &dst[:1][0]
	m := Message{NewFrame(FlagUnfragmented|FlagFinal, []byte("x"))}
	dst, err := EncodeInto(dst, m)
	if err != nil {
		t.Fatal(err)
	}
	if &dst[:1][0] != orig {
		t.Fatal("EncodeInto did not reuse the provided backing array")
	}
}

func TestBadOptions(t *testing.T) {
	if _, err := NewDecoder(WithMaxMessageSize(3)); err == nil {
		t.Fatal("expected error for small MaxMessageSize")
	}
	if _, err := NewDecoder(WithMaxDepth(0)); err == nil {
		t.Fatal("expected error for zero MaxDepth")
	}
}

func TestResetReuse(t *testing.T) {
	d, _ := NewDecoder()
	bad := rawFrameBytes(3, 0, nil)
	if _, _, err := d.Write(bad); !errors.Is(err, ErrFrameLength) {
		t.Fatal(err)
	}
	d.Reset()
	good := rawFrame(FlagUnfragmented|FlagFinal, []byte("ok"))
	msgs, n, err := d.Write(good)
	if err != nil || n != len(good) || len(msgs) != 1 {
		t.Fatalf("after reset: %v %d %d", err, n, len(msgs))
	}
}

func concat(parts ...[]byte) []byte {
	var out []byte
	for _, p := range parts {
		out = append(out, p...)
	}
	return out
}
