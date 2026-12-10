package rtr

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"math/rand"
	"reflect"
	"testing"
)

func samplePDUs() []PDU {
	var v4 [4]byte
	copy(v4[:], []byte{192, 0, 2, 0})
	var v6 [16]byte
	copy(v6[:], []byte{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1})
	nested, _ := Encode(&SerialQuery{Serial: 42})
	return []PDU{
		&SerialQuery{Serial: 0xdeadbeef},
		&ResetQuery{},
		&CacheResponse{SessionID: 0x1234},
		&IPv4Prefix{Flags: FlagAnnounce, PrefixLen: 24, MaxLen: 24, AutonomousSystem: 65000, Prefix: v4},
		&IPv4Prefix{Flags: FlagWithdraw, PrefixLen: 0, MaxLen: 32, AutonomousSystem: 4200000000, Prefix: v4},
		&IPv6Prefix{Flags: FlagAnnounce, PrefixLen: 48, MaxLen: 64, AutonomousSystem: 65001, Prefix: v6},
		&IPv6Prefix{Flags: FlagWithdraw, PrefixLen: 128, MaxLen: 128, AutonomousSystem: 1, Prefix: v6},
		&EndOfData{SessionID: 7, Serial: 99, Interval: 600, Retry: 30, Expire: 3600},
		&CacheReset{},
		&ErrorReport{ErrorCode: ErrCodeInternalError, ErroneousPDU: nested, ErrorText: []byte("hello world")},
		&ErrorReport{ErrorCode: ErrCodeNoDataAvailable},
	}
}

func mustEncode(t testing.TB, p PDU) []byte {
	t.Helper()
	b, err := Encode(p)
	if err != nil {
		t.Fatalf("encode %T: %v", p, err)
	}
	return b
}

func TestRoundTripAllPDUTypes(t *testing.T) {
	for _, want := range samplePDUs() {
		wire := mustEncode(t, want)
		got, n, err := DecodeFrame(wire)
		if err != nil {
			t.Fatalf("decode %T: %v", want, err)
		}
		if n != len(wire) {
			t.Fatalf("%T consumed %d of %d", want, n, len(wire))
		}
		if !reflect.DeepEqual(got, want) {
			t.Fatalf("%T mismatch:\n got  %#v\n want %#v", want, got, want)
		}
		rewire, err := Encode(got)
		if err != nil || !bytes.Equal(rewire, wire) {
			t.Fatalf("%T re-encode mismatch", want)
		}
	}
}

func TestDecodeFrameIncomplete(t *testing.T) {
	wire := mustEncode(t, &EndOfData{SessionID: 1, Serial: 2, Interval: 3, Retry: 4, Expire: 5})
	for cut := 0; cut < len(wire); cut++ {
		_, n, err := DecodeFrame(wire[:cut])
		if !errors.Is(err, ErrIncomplete) {
			t.Fatalf("cut=%d want ErrIncomplete, got %v", cut, err)
		}
		if n != 0 {
			t.Fatalf("cut=%d consumed bytes while incomplete", cut)
		}
	}
	_, _, err := DecodeFrame(nil)
	if !errors.Is(err, ErrIncomplete) {
		t.Fatalf("nil buffer: want ErrIncomplete, got %v", err)
	}
}

func TestDecodeFrameRejectsBadHeader(t *testing.T) {
	base := mustEncode(t, &SerialQuery{Serial: 1})
	cases := []struct {
		name string
		mut  func([]byte)
		want error
	}{
		{"bad version", func(b []byte) { b[0] = 1 }, ErrBadVersion},
		{"unknown type", func(b []byte) { b[1] = 17 }, ErrUnknownType},
		{"unsupported router key", func(b []byte) { b[1] = TypeRouterKey }, ErrUnsupportedType},
		{"length below header", func(b []byte) { b[7] = 7 }, ErrBadLength},
		{"tampered fixed length", func(b []byte) { b[7] = 13 }, ErrBadLength},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			bad := append([]byte(nil), base...)
			tc.mut(bad)
			// A tampered length must point inside the available buffer so
			// that the fixed-size check, not the incomplete check, fires.
			if tc.name == "tampered fixed length" {
				for len(bad) < 13 {
					bad = append(bad, 0)
				}
			}
			_, n, err := DecodeFrame(bad)
			if !errors.Is(err, tc.want) {
				t.Fatalf("want %v, got %v", tc.want, err)
			}
			if n != 0 {
				t.Fatalf("rejected frame consumed %d bytes", n)
			}
		})
	}

	// A non-zero reserved octet in a common header is rejected.
	reset := mustEncode(t, &ResetQuery{})
	reset[2] = 1
	if _, _, err := DecodeFrame(reset); !errors.Is(err, ErrReserved) {
		t.Fatalf("reserved: want ErrReserved, got %v", err)
	}
}

func TestRejectsFixedSizeMismatch(t *testing.T) {
	types := []PDU{
		&ResetQuery{}, &CacheResponse{SessionID: 1},
		&IPv4Prefix{Flags: 1, PrefixLen: 1, MaxLen: 1, AutonomousSystem: 1},
		&IPv6Prefix{Flags: 1, PrefixLen: 1, MaxLen: 1, AutonomousSystem: 1},
		&EndOfData{}, &CacheReset{},
	}
	for _, p := range types {
		wire := mustEncode(t, p)
		declared := len(wire) + 1
		wire[7] = byte(declared) // all these PDUs are shorter than 256
		for len(wire) < declared {
			wire = append(wire, 0)
		}
		if _, _, err := DecodeFrame(wire); !errors.Is(err, ErrBadLength) {
			t.Fatalf("%T tampered length: want ErrBadLength, got %v", p, err)
		}
	}
}

func TestPrefixBounds(t *testing.T) {
	v4cases := []IPv4Prefix{
		{PrefixLen: 33, MaxLen: 33, Flags: 1},
		{PrefixLen: 20, MaxLen: 19, Flags: 1},
		{PrefixLen: 0, MaxLen: 33, Flags: 1},
		{PrefixLen: 8, MaxLen: 8, Flags: 2},
	}
	for i, p := range v4cases {
		_, err := Encode(&p)
		if !errors.Is(err, ErrBadPrefix) && !errors.Is(err, ErrBadFlags) {
			t.Fatalf("v4 case %d encode: want field error, got %v", i, err)
		}
	}
	v6cases := []IPv6Prefix{
		{PrefixLen: 129, MaxLen: 129, Flags: 1},
		{PrefixLen: 64, MaxLen: 63, Flags: 1},
		{PrefixLen: 0, MaxLen: 129, Flags: 1},
		{PrefixLen: 10, MaxLen: 10, Flags: 4},
	}
	for i, p := range v6cases {
		_, err := Encode(&p)
		if !errors.Is(err, ErrBadPrefix) && !errors.Is(err, ErrBadFlags) {
			t.Fatalf("v6 case %d encode: want field error, got %v", i, err)
		}
	}

	goodV4 := mustEncode(t, &IPv4Prefix{Flags: 1, PrefixLen: 24, MaxLen: 24, AutonomousSystem: 1})
	t.Run("v4 wire mutations", func(t *testing.T) {
		mutate := func(idx int, val byte) []byte {
			bad := append([]byte(nil), goodV4...)
			bad[idx] = val
			return bad
		}
		if _, _, err := DecodeFrame(mutate(9, 33)); !errors.Is(err, ErrBadPrefix) {
			t.Fatalf("prefixlen 33: %v", err)
		}
		if _, _, err := DecodeFrame(mutate(10, 23)); !errors.Is(err, ErrBadPrefix) {
			t.Fatalf("maxlen<prefixlen: %v", err)
		}
		if _, _, err := DecodeFrame(mutate(8, 0x80)); !errors.Is(err, ErrBadFlags) {
			t.Fatalf("flags: %v", err)
		}
		if _, _, err := DecodeFrame(mutate(11, 1)); !errors.Is(err, ErrReserved) {
			t.Fatalf("reserved@11: %v", err)
		}
	})

	goodV6 := mustEncode(t, &IPv6Prefix{Flags: 1, PrefixLen: 64, MaxLen: 64, AutonomousSystem: 1})
	mutateV6 := func(idx int, val byte) []byte {
		bad := append([]byte(nil), goodV6...)
		bad[idx] = val
		return bad
	}
	if _, _, err := DecodeFrame(mutateV6(9, 129)); !errors.Is(err, ErrBadPrefix) {
		t.Fatalf("v6 prefixlen 129: %v", err)
	}
	if _, _, err := DecodeFrame(mutateV6(10, 63)); !errors.Is(err, ErrBadPrefix) {
		t.Fatalf("v6 maxlen<prefixlen: %v", err)
	}
	if _, _, err := DecodeFrame(mutateV6(11, 1)); !errors.Is(err, ErrReserved) {
		t.Fatalf("v6 reserved: %v", err)
	}
	if _, _, err := DecodeFrame(mutateV6(8, 0x10)); !errors.Is(err, ErrBadFlags) {
		t.Fatalf("v6 flags: %v", err)
	}
}

func TestErrorReportBounds(t *testing.T) {
	nested := mustEncode(t, &ResetQuery{})
	good := mustEncode(t, &ErrorReport{ErrorCode: 1, ErroneousPDU: nested, ErrorText: []byte("héllo")})

	bad := append([]byte(nil), good...)
	bad[15] = 0xff // inflate nested PDU length past enclosing bounds
	if _, _, err := DecodeFrame(bad); !errors.Is(err, ErrOverflow) {
		t.Fatalf("nested overflow: want ErrOverflow, got %v", err)
	}

	bad = append([]byte(nil), good...)
	textLenOff := 16 + len(nested)
	bad[textLenOff+3] = 0xff
	if _, _, err := DecodeFrame(bad); !errors.Is(err, ErrBadLength) {
		t.Fatalf("text overflow: want ErrBadLength, got %v", err)
	}

	bad = append([]byte(nil), good...)
	// Corrupt a continuation byte of the multi-byte rune; declared length
	// stays consistent, only the UTF-8 validity is broken.
	textStart := len(good) - len("héllo")
	bad[textStart+1] = 0xff
	if _, _, err := DecodeFrame(bad); !errors.Is(err, ErrBadText) {
		t.Fatalf("utf8: want ErrBadText, got %v", err)
	}

	bad = append([]byte(nil), good...)
	bad[7] = 10
	if _, _, err := DecodeFrame(bad); !errors.Is(err, ErrBadLength) {
		t.Fatalf("min length: want ErrBadLength, got %v", err)
	}

	// Zero-length nested and text are legal.
	empty := mustEncode(t, &ErrorReport{ErrorCode: ErrCodeCorruptData})
	if _, _, err := DecodeFrame(empty); err != nil {
		t.Fatalf("empty error report: %v", err)
	}

	if _, err := Encode(&ErrorReport{ErrorText: []byte{0xff}}); !errors.Is(err, ErrBadText) {
		t.Fatalf("encode utf8: want ErrBadText, got %v", err)
	}
}

func TestPDUTooLarge(t *testing.T) {
	wire := mustEncode(t, &CacheReset{})
	if _, _, err := DecodeFrameN(wire, 7); !errors.Is(err, ErrPDUTooLarge) {
		t.Fatalf("want ErrPDUTooLarge, got %v", err)
	}
	// Streaming decoders cannot be configured below the 8-octet header size.
	if _, err := NewDecoder(bytes.NewReader(nil), WithMaxPDU(7)); err == nil {
		t.Fatal("expected construction error for bound below header size")
	}
	d, err := NewDecoder(bytes.NewReader(wire), WithMaxPDU(8))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := d.Next(); err != nil {
		t.Fatalf("8-byte frame within bound: %v", err)
	}

	big := append([]byte(nil), wire...)
	big[7] = 9 // declares 9 bytes, above the bound of 8
	d2, err := NewDecoder(bytes.NewReader(big), WithMaxPDU(8))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := d2.Next(); !errors.Is(err, ErrPDUTooLarge) {
		t.Fatalf("stream want ErrPDUTooLarge, got %v", err)
	}
}

// chunkReader delivers data through Read calls whose sizes follow nextSize.
type chunkReader struct {
	data     []byte
	pos      int
	nextSize func() int
}

func (c *chunkReader) Read(p []byte) (int, error) {
	if c.pos >= len(c.data) {
		return 0, io.EOF
	}
	size := c.nextSize()
	if size < 1 {
		size = 1
	}
	if size > len(p) {
		size = len(p)
	}
	if remain := len(c.data) - c.pos; size > remain {
		size = remain
	}
	n := copy(p, c.data[c.pos:c.pos+size])
	c.pos += n
	return n, nil
}

type streamResult struct {
	types  []uint8
	offset int64
	err    error
}

func collectStream(t testing.TB, r io.Reader, opts ...Option) streamResult {
	t.Helper()
	d, err := NewDecoder(r, opts...)
	if err != nil {
		t.Fatal(err)
	}
	res := streamResult{}
	for {
		p, err := d.Next()
		if err != nil {
			res.err = err
			res.offset = d.Offset()
			return res
		}
		res.types = append(res.types, p.PDUType())
	}
}

func buildMixedStream(t testing.TB) ([]byte, []uint8) {
	var buf bytes.Buffer
	var types []uint8
	enc := NewEncoder(&buf)
	for _, p := range samplePDUs() {
		if err := enc.Write(p); err != nil {
			t.Fatal(err)
		}
		types = append(types, p.PDUType())
	}
	return buf.Bytes(), types
}

func buildCorruptStream(t testing.TB) ([]byte, int64) {
	good, _ := buildMixedStream(t)
	firstLen := len(mustEncode(t, samplePDUs()[0]))
	corrupt := append([]byte(nil), good...)
	corrupt[firstLen] = 9 // illegal version at start of the second PDU
	return corrupt, int64(firstLen)
}

func assertEquivalent(t *testing.T, got, want streamResult, name string) {
	t.Helper()
	if !reflect.DeepEqual(got.types, want.types) {
		t.Fatalf("%s PDU sequence mismatch:\n got  %v\n want %v", name, got.types, want.types)
	}
	if got.offset != want.offset {
		t.Fatalf("%s rejection offset mismatch: got %d want %d", name, got.offset, want.offset)
	}
	if !errors.Is(got.err, want.err) {
		t.Fatalf("%s error mismatch: got %v want %v", name, got.err, want.err)
	}
}

func TestFragmentationEquivalence(t *testing.T) {
	good, _ := buildMixedStream(t)
	baseline := collectStream(t, bytes.NewReader(good))
	if baseline.err != io.EOF {
		t.Fatalf("baseline: %v", baseline.err)
	}

	// Byte-at-a-time delivery.
	assertEquivalent(t, collectStream(t, &chunkReader{
		data:     good,
		nextSize: func() int { return 1 },
	}), baseline, "byte-at-a-time")

	rng := rand.New(rand.NewSource(20261210))
	for iter := 0; iter < 40; iter++ {
		r := &chunkReader{
			data:     good,
			nextSize: func() int { return 1 + rng.Intn(7) },
		}
		assertEquivalent(t, collectStream(t, r), baseline, "random-shard")
	}

	// Corrupt stream: rejection point and prefix sequence must also match.
	corrupt, rejectAt := buildCorruptStream(t)
	want := streamResult{
		types:  []uint8{TypeSerialQuery},
		offset: rejectAt,
		err:    ErrBadVersion,
	}
	assertEquivalent(t, collectStream(t, bytes.NewReader(corrupt)), want, "corrupt-block")
	assertEquivalent(t, collectStream(t, &chunkReader{
		data:     corrupt,
		nextSize: func() int { return 1 },
	}), want, "corrupt-byte-at-a-time")
	for iter := 0; iter < 20; iter++ {
		r := &chunkReader{
			data:     corrupt,
			nextSize: func() int { return 1 + rng.Intn(5) },
		}
		assertEquivalent(t, collectStream(t, r), want, "corrupt-random-shard")
	}
}

func TestTruncatedStream(t *testing.T) {
	good, _ := buildMixedStream(t)
	rng := rand.New(rand.NewSource(42))
	for cut := 1; cut < len(good); cut += 1 + rng.Intn(11) {
		res := collectStream(t, bytes.NewReader(good[:cut]))
		// A cut landing on a frame boundary yields a clean EOF; any other
		// cut must surface an incomplete / unexpected-EOF condition.
		if !errors.Is(res.err, io.ErrUnexpectedEOF) && !errors.Is(res.err, ErrIncomplete) && !errors.Is(res.err, io.EOF) {
			t.Fatalf("cut=%d: unexpected err %v", cut, res.err)
		}
	}
}

func TestConcurrentSessions(t *testing.T) {
	good, types := buildMixedStream(t)
	const sessions = 32
	done := make(chan error, sessions)
	for s := 0; s < sessions; s++ {
		go func(seed int64) {
			rng := rand.New(rand.NewSource(seed))
			r := &chunkReader{
				data:     good,
				nextSize: func() int { return 1 + rng.Intn(9) },
			}
			res := collectStream(t, r)
			if !reflect.DeepEqual(res.types, types) || res.err != io.EOF {
				done <- res.err
				return
			}
			done <- nil
		}(int64(s) + 1)
	}
	for s := 0; s < sessions; s++ {
		if err := <-done; err != nil {
			t.Fatalf("session %d: %v", s, err)
		}
	}
}

func TestMemoryBound(t *testing.T) {
	// A PDU declaring a length just above a tight bound must be rejected
	// without the decoder ever retaining more than the bound.
	huge := make([]byte, 8)
	huge[0] = Version
	huge[1] = TypeCacheReset
	const bound = 32
	huge[7] = uint8(bound) // declares 32 bytes but only 8 arrive
	d, err := NewDecoder(bytes.NewReader(huge), WithMaxPDU(bound))
	if err != nil {
		t.Fatal(err)
	}
	_, err = d.Next()
	if !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("want UnexpectedEOF on truncated over-sized PDU, got %v", err)
	}
	if cap(d.buf) > bound {
		t.Fatalf("retained buffer %d exceeds bound %d", cap(d.buf), bound)
	}

	// Declared length above the bound is rejected immediately.
	huge[7] = uint8(bound) + 1
	d2, err := NewDecoder(bytes.NewReader(huge), WithMaxPDU(bound))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := d2.Next(); !errors.Is(err, ErrPDUTooLarge) {
		t.Fatalf("want ErrPDUTooLarge, got %v", err)
	}
}

func TestDefaultBoundIsFourMiB(t *testing.T) {
	if DefaultMaxPDU != 4<<20 {
		t.Fatalf("DefaultMaxPDU = %d, want 4 MiB", DefaultMaxPDU)
	}
	// A header advertising a length above the default bound must be
	// rejected immediately, with no buffer retained above the bound.
	hdr := make([]byte, 8)
	hdr[1] = TypeCacheReset
	binary.BigEndian.PutUint32(hdr[4:8], uint32(DefaultMaxPDU+1))
	d, err := NewDecoder(bytes.NewReader(hdr))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := d.Next(); !errors.Is(err, ErrPDUTooLarge) {
		t.Fatalf("want ErrPDUTooLarge, got %v", err)
	}
	if cap(d.buf) > DefaultMaxPDU {
		t.Fatalf("retained %d exceeds default bound", cap(d.buf))
	}
}

func TestNoPanicOnGarbage(t *testing.T) {
	rng := rand.New(rand.NewSource(7))
	defer func() {
		if r := recover(); r != nil {
			t.Fatalf("decoder panicked: %v", r)
		}
	}()
	for iter := 0; iter < 2000; iter++ {
		n := rng.Intn(96)
		garbage := make([]byte, n)
		rng.Read(garbage)
		// Frame-level entry point.
		_, _, _ = DecodeFrame(garbage)
		// Streaming entry point with byte-at-a-time delivery.
		d, err := NewDecoder(&chunkReader{
			data:     garbage,
			nextSize: func() int { return 1 },
		})
		if err != nil {
			t.Fatal(err)
		}
		for {
			if _, err := d.Next(); err != nil {
				break
			}
		}
	}
}

func TestStreamOffsetTracking(t *testing.T) {
	good, _ := buildMixedStream(t)
	corrupt, rejectAt := buildCorruptStream(t)
	d, err := NewDecoder(bytes.NewReader(corrupt))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := d.Next(); err != nil {
		t.Fatalf("first PDU: %v", err)
	}
	_, err = d.Next()
	var pe *ProtocolError
	if !errors.As(err, &pe) {
		t.Fatalf("want ProtocolError, got %T %v", err, err)
	}
	if pe.Offset != rejectAt {
		t.Fatalf("offset = %d, want %d", pe.Offset, rejectAt)
	}
	// Good stream offset ends at total length.
	d2, _ := NewDecoder(bytes.NewReader(good))
	for {
		if _, err := d2.Next(); err != nil {
			if err != io.EOF {
				t.Fatal(err)
			}
			break
		}
	}
	if d2.Offset() != int64(len(good)) {
		t.Fatalf("final offset %d want %d", d2.Offset(), len(good))
	}
}
