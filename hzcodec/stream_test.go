package hzcodec

import (
	"bytes"
	"errors"
	"fmt"
	"math/rand"
	"testing"
)

// corpus builds a representative mixed stream containing every legal frame
// shape, plus several malformed streams used for rejection-position checks.
func corpus(t *testing.T) ([]Message, []byte) {
	msgs := []Message{
		{NewFrame(FlagUnfragmented|FlagFinal, []byte("single-frame message"))},
		{
			NewFrame(FlagUnfragmented, []byte("initial")),
			NewFrame(0, make([]byte, 128)),
			NewFrame(0, make([]byte, 257)),
			NewFrame(FlagFinal, []byte("tail")),
		},
		{
			NewFrame(FlagUnfragmented, []byte("g")),
			BeginFrame(),
			NewFrame(0, []byte("a")),
			BeginFrame(),
			NewFrame(0, []byte("b")),
			EndFrame(),
			NewFrame(0, []byte("c")),
			EndFrame(),
			NewFrame(FlagFinal, []byte("z")),
		},
		{
			NewFrame(0, make([]byte, 700)),
			NewFrame(0, make([]byte, 1)),
			NewFrame(FlagFinal, make([]byte, 33)),
		},
	}
	var stream []byte
	for _, m := range msgs {
		b, err := EncodeMessage(m)
		if err != nil {
			t.Fatal(err)
		}
		stream = append(stream, b...)
	}
	return msgs, stream
}

func feedAll(d *Decoder, chunks [][]byte) ([]Message, int, error) {
	var all []Message
	consumed := 0
	for _, c := range chunks {
		msgs, _, err := d.Write(c)
		all = append(all, msgs...)
		consumed = int(d.Offset())
		if err != nil {
			return all, consumed, err
		}
	}
	return all, consumed, nil
}

func splitWhole(p []byte) [][]byte { return [][]byte{p} }

func splitByte(p []byte) [][]byte {
	out := make([][]byte, len(p))
	for i := range p {
		out[i] = p[i : i+1]
	}
	return out
}

func splitRandom(p []byte, r *rand.Rand) [][]byte {
	var out [][]byte
	for len(p) > 0 {
		k := r.Intn(13) + 1
		if k > len(p) {
			k = len(p)
		}
		out = append(out, p[:k])
		p = p[k:]
	}
	return out
}

func TestSplitEquivalence(t *testing.T) {
	wantMsgs, stream := corpus(t)

	runs := []struct {
		name   string
		chunks [][]byte
	}{
		{"whole", splitWhole(stream)},
		{"byte", splitByte(stream)},
		{"random-a", splitRandom(stream, rand.New(rand.NewSource(1)))},
		{"random-b", splitRandom(stream, rand.New(rand.NewSource(42)))},
		{"random-c", splitRandom(stream, rand.New(rand.NewSource(99)))},
	}

	reference, refN, err := feedAll(mustDecoder(t), runs[0].chunks)
	if err != nil {
		t.Fatal(err)
	}
	if refN != len(stream) {
		t.Fatalf("reference consumed %d of %d", refN, len(stream))
	}

	for _, run := range runs[1:] {
		t.Run(run.name, func(t *testing.T) {
			got, n, err := feedAll(mustDecoder(t), run.chunks)
			if err != nil {
				t.Fatal(err)
			}
			if n != refN {
				t.Fatalf("consumed %d want %d", n, refN)
			}
			if len(got) != len(reference) {
				t.Fatalf("messages %d want %d", len(got), len(reference))
			}
			for i := range reference {
				assertMessageEqual(t, got[i], reference[i])
			}
			if err := mustDecoder(t).Close(); err != nil {
				t.Fatalf("fresh close: %v", err)
			}
		})
	}

	// Sanity: reference content equals the source messages.
	for i := range wantMsgs {
		assertMessageEqual(t, reference[i], wantMsgs[i])
	}
}

func TestSplitEquivalenceOnMalformed(t *testing.T) {
	prefix, _ := corpus(t)
	prefixBytes := encodeAll(t, prefix)

	cases := []struct {
		name string
		bad  []byte
		want error
	}{
		{"short frame", rawFrameBytes(4, FlagFinal, nil), ErrFrameLength},
		{"unknown flag", rawFrameBytes(7, 0x4000, []byte("x")), ErrFlags},
		{"unmatched end", rawFrameBytes(HeaderLen, FlagEnd, nil), ErrGroup},
		{"empty abuse", rawFrameBytes(HeaderLen, FlagBegin|FlagFinal, nil), ErrEmptyFrame},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			stream := append(append([]byte(nil), prefixBytes...), tc.bad...)
			whole := runOne(t, splitWhole(stream))
			byt := runOne(t, splitByte(stream))
			rnd := runOne(t, splitRandom(stream, rand.New(rand.NewSource(7))))

			for _, r := range []result{whole, byt, rnd} {
				if !errors.Is(r.err, tc.want) {
					t.Fatalf("err %v want %v", r.err, tc.want)
				}
				if r.consumed != whole.consumed || r.offset != whole.offset {
					t.Fatalf("reject position drift: %+v vs %+v", r, whole)
				}
				if r.messages != len(prefix) {
					t.Fatalf("messages before error %d want %d", r.messages, len(prefix))
				}
			}
		})
	}
}

type result struct {
	messages int
	consumed int
	offset   int64
	err      error
}

func runOne(t *testing.T, chunks [][]byte) result {
	t.Helper()
	d := mustDecoder(t)
	msgs, n, err := feedAll(d, chunks)
	r := result{messages: len(msgs), consumed: n, err: err}
	var pe *Error
	if errors.As(err, &pe) {
		r.offset = pe.Offset
	}
	return r
}

func mustDecoder(t *testing.T) *Decoder {
	t.Helper()
	d, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	return d
}

func encodeAll(t *testing.T, msgs []Message) []byte {
	t.Helper()
	var out []byte
	for _, m := range msgs {
		b, err := EncodeMessage(m)
		if err != nil {
			t.Fatal(err)
		}
		out = append(out, b...)
	}
	return out
}

func TestTruncatedEquivalence(t *testing.T) {
	_, stream := corpus(t)
	for cut := 1; cut < len(stream); cut += 37 {
		partial := stream[:cut]
		d1 := mustDecoder(t)
		_, n1, err1 := d1.Write(partial)
		cErr1 := d1.Close()

		d2 := mustDecoder(t)
		msgs2, n2, err2 := feedAll(d2, splitByte(partial))
		cErr2 := d2.Close()

		if (err1 != nil) != (err2 != nil) || n1 != n2 {
			t.Fatalf("cut %d write divergence: %v/%d vs %v/%d", cut, err1, n1, err2, n2)
		}
		if (cErr1 == nil) != (cErr2 == nil) {
			t.Fatalf("cut %d close divergence: %v vs %v", cut, cErr1, cErr2)
		}
		if cErr1 != nil && !errors.Is(cErr1, ErrTruncated) {
			t.Fatalf("cut %d unexpected close err %v", cut, cErr1)
		}
		_ = msgs2
	}
}

func TestAdversarialNoPanic(t *testing.T) {
	rng := rand.New(rand.NewSource(1234))
	sizes := []int{0, 1, 5, 6, 7, 12, 64, 4096}
	for iter := 0; iter < 200; iter++ {
		n := sizes[rng.Intn(len(sizes))]
		buf := make([]byte, n)
		rng.Read(buf)
		// Occasionally plant plausible length/flag fields.
		if n >= HeaderLen {
			if rng.Intn(2) == 0 {
				decl := rng.Intn(40)
				buf[0] = byte(decl >> 24)
				buf[1] = byte(decl >> 16)
				buf[2] = byte(decl >> 8)
				buf[3] = byte(decl)
			}
			buf[4] = byte(rng.Intn(16))
		}

		d := mustDecoder(t)
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("panic on random input: %v", r)
				}
			}()
			_, _, _ = d.Write(buf)
			_ = d.Close()
		}()
	}
}

func TestMessageFrameAccess(t *testing.T) {
	m := Message{
		NewFrame(FlagUnfragmented, []byte("a")),
		BeginFrame(),
		NewFrame(0, []byte("b")),
		EndFrame(),
		NewFrame(FlagFinal, []byte("c")),
	}
	wire, err := EncodeMessage(m)
	if err != nil {
		t.Fatal(err)
	}
	d := mustDecoder(t)
	got, n, err := d.Write(wire)
	if err != nil || n != len(wire) || len(got) != 1 {
		t.Fatalf("decode: %v n=%d msgs=%d", err, n, len(got))
	}
	assertMessageEqual(t, got[0], m)
	var re bytes.Buffer
	for _, f := range got[0] {
		fmt.Fprintf(&re, "%x", f.Flags)
	}
	if re.Len() == 0 {
		t.Fatal("flags not readable")
	}
}
