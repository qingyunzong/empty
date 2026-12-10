package lisp

import (
	"encoding/binary"
	"testing"
)

// mutate applies each single-byte corruption in turn to a known-good frame.
func mutateAll(t *testing.T, base []byte, check func(*testing.T, []byte)) {
	t.Helper()
	for i := range base {
		for _, v := range []byte{0x00, 0xff, 0x7f, 0x80} {
			if base[i] == v {
				continue
			}
			dup := append([]byte(nil), base...)
			dup[i] = v
			check(t, dup)
		}
	}
}

func TestSingleByteCorruptionNeverPanics(t *testing.T) {
	frames := [][]byte{}
	for _, m := range []Message{
		sampleMapRequest(2),
		sampleReply(),
		sampleRegister(),
		sampleNotify(true),
		sampleECM(sampleReply(), false),
		sampleECM(sampleReply(), true),
	} {
		w, err := Marshal(m)
		if err != nil {
			t.Fatal(err)
		}
		frames = append(frames, w)
	}
	for _, f := range frames {
		mutateAll(t, f, func(t *testing.T, corrupted []byte) {
			// Must return an error or a valid message, but never panic.
			_, _ = DecodeFrame(corrupted)
			d := NewDecoder(nil)
			_, _ = d.Write(corrupted)
			for {
				m, err := d.Next()
				if err != nil || m == nil {
					break
				}
			}
		})
	}
}

func TestInvalidMessageType(t *testing.T) {
	for _, typ := range []byte{0, 5, 6, 7, 9, 15} {
		b := []byte{typ << 4, 0, 0, 0}
		_, err := DecodeFrame(b)
		if err == nil {
			t.Fatalf("type %d accepted", typ)
		}
		if fe, ok := err.(*FrameError); !ok || fe.Kind != KindUnknownMessageType {
			t.Fatalf("type %d: want KindUnknownMessageType, got %v", typ, err)
		}
	}
}

func TestTruncatedFrames(t *testing.T) {
	base, err := Marshal(sampleReply())
	if err != nil {
		t.Fatal(err)
	}
	for cut := 1; cut < len(base); cut++ {
		if _, err := DecodeFrame(base[:cut]); err == nil {
			// A prefix can only decode if it happens to be a complete smaller
			// frame, which cannot happen for a single Map-Reply prefix.
			t.Fatalf("prefix of length %d unexpectedly decoded", cut)
		}
	}
}

func TestInflatedRecordCount(t *testing.T) {
	base, _ := Marshal(sampleReply())
	// The 4th wire byte is the record count; claim thousands of records.
	corrupt := append([]byte(nil), base...)
	corrupt[3] = 0xff
	_, err := DecodeFrame(corrupt)
	if err == nil {
		t.Fatal("inflated record count accepted")
	}
	fe := err.(*FrameError)
	if fe.Kind != KindTruncated && fe.Kind != KindBadCount {
		t.Fatalf("unexpected kind: %v", fe)
	}
}

func TestInflatedLocatorCount(t *testing.T) {
	rec := sampleRecord(1, false)
	reply := &MapReply{Nonce: 1, Records: []MapRecord{rec}}
	base, _ := Marshal(reply)
	// Locator count sits right after the 4-byte record TTL (header 12 + 4).
	locCountOff := 12 + 4
	corrupt := append([]byte(nil), base...)
	corrupt[locCountOff] = 200
	_, err := DecodeFrame(corrupt)
	if err == nil {
		t.Fatal("inflated locator count accepted")
	}
}

func TestLocatorCountClaimsMoreThanFrameHolds(t *testing.T) {
	// A record whose locator count is large but whose frame ends right after
	// the EID address must be rejected, never pre-allocated.
	w := newWriter()
	w.u8(uint8(TypeMapReply) << 4)
	w.u8(0)
	w.u8(0)
	w.u8(1)
	w.u64(1)
	w.u32(60) // TTL
	w.u8(250) // locator count (lie)
	w.u8(24)  // mask
	w.u8(0)   // flags
	w.u8(0)   // version high
	w.u8(0)   // version low
	w.u16(uint16(AFIIPv4))
	w.u8(10)
	w.u8(0)
	w.u8(0)
	w.u8(0)
	_, err := DecodeFrame(w.b)
	if err == nil {
		t.Fatal("frame with phantom locators accepted")
	}
	if fe := err.(*FrameError); fe.Kind != KindTruncated {
		t.Fatalf("want KindTruncated, got %v", fe)
	}
}

func TestChunkedRejectionOffsetForECM(t *testing.T) {
	ecm, _ := Marshal(sampleECM(sampleReply(), false))
	// Corrupt the inner message type (offset inside the UDP payload).
	corrupt := append([]byte(nil), ecm...)
	innerStart := 4 + 20 + 8
	corrupt[innerStart] = 0xf0 // unknown type nibble

	offsets := map[int64]bool{}
	for _, split := range []func(int) []int{wholeChunks, byteChunks, randomChunks(7)} {
		d := NewDecoder(nil)
		pos := 0
		var got *FrameError
		for _, size := range split(len(corrupt)) {
			if _, err := d.Write(corrupt[pos : pos+size]); err != nil {
				t.Fatal(err)
			}
			pos += size
			for {
				m, err := d.Next()
				if err != nil {
					got = err.(*FrameError)
				}
				if m == nil || got != nil {
					break
				}
			}
			if got != nil {
				break
			}
		}
		if got == nil {
			t.Fatal("expected rejection of corrupted ECM")
		}
		offsets[got.Offset] = true
	}
	if len(offsets) != 1 {
		t.Fatalf("rejection offsets differ across chunkings: %v", offsets)
	}
}

func TestBadAFIRejected(t *testing.T) {
	rec := sampleRecord(1, false)
	reply := &MapReply{Nonce: 1, Records: []MapRecord{rec}}
	base, _ := Marshal(reply)
	// EID AFI is the 2 bytes right before the 4-byte EID address.
	afiOff := len(base) - 4 - 4 - (12 + 4) // compute below robustly
	_ = afiOff
	// Locate the AFI 0x0001 directly in the record header region and flip it
	// to an unassigned value 0x0003.
	for i := 12; i+1 < len(base)-4; i++ {
		if base[i] == 0x00 && base[i+1] == 0x01 {
			corrupt := append([]byte(nil), base...)
			corrupt[i+1] = 0x03
			_, err := DecodeFrame(corrupt)
			if err == nil || err.(*FrameError).Kind != KindBadAFI {
				t.Fatalf("offset %d: want KindBadAFI, got %v", i, err)
			}
			return
		}
	}
	t.Fatal("did not locate EID AFI field")
}

func TestMaskBeyondAddressWidth(t *testing.T) {
	cases := []struct {
		name string
		afi  AFI
		mask uint8
	}{
		{"v4 /33", AFIIPv4, 33},
		{"v4 /255", AFIIPv4, 255},
		{"v6 /129", AFIIPv6, 129},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			rec := MapRecord{
				TTL: 1, EIDAFI: tc.afi, MaskLen: tc.mask,
				EID: sampleRecord(0, tc.afi == AFIIPv6).EID,
			}
			reply := &MapReply{Nonce: 1, Records: []MapRecord{rec}}
			if _, err := Marshal(reply); err == nil {
				t.Fatal("encoder accepted oversized mask")
			}
			// Hand-craft the wire frame to prove the decoder also rejects it.
			w := buildRecordWire(t, rec)
			if _, err := DecodeFrame(w); err == nil || err.(*FrameError).Kind != KindBadMask {
				t.Fatalf("decoder did not reject mask %d: %v", tc.mask, err)
			}
		})
	}
}

func buildRecordWire(t *testing.T, rec MapRecord) []byte {
	t.Helper()
	w := newWriter()
	w.u8(uint8(TypeMapReply) << 4)
	w.u8(0)
	w.u8(0)
	w.u8(1)
	w.u64(1)
	w.u32(rec.TTL)
	w.u8(rec.LocatorCount)
	w.u8(rec.MaskLen)
	w.u8(0)
	w.u8(0)
	w.u8(0)
	width, _ := rec.EIDAFI.addrWidth()
	w.u16(uint16(rec.EIDAFI))
	for i := 0; i < width; i++ {
		w.u8(0)
	}
	return w.b
}

func TestNestingLimitEnforced(t *testing.T) {
	// Build a chain deeper than the default encapsulation limit.
	var msg Message = sampleReply()
	for i := 0; i < DefaultMaxEncapsulationDepth+2; i++ {
		msg = sampleECM(msg, false)
	}
	wire, err := Marshal(msg)
	if err == nil {
		t.Fatal("encoder accepted over-deep nesting")
	}

	// A chain exactly at the limit is valid.
	var atLimit Message = sampleReply()
	for i := 0; i < DefaultMaxEncapsulationDepth; i++ {
		atLimit = sampleECM(atLimit, false)
	}
	wire, err = Marshal(atLimit)
	if err != nil {
		t.Fatalf("depth-at-limit rejected: %v", err)
	}
	if _, err := DecodeFrame(wire); err != nil {
		t.Fatalf("depth-at-limit decode failed: %v", err)
	}

	// A custom smaller limit must also be honored by the streaming decoder.
	d := NewDecoder(&Config{MaxFrameBytes: 1 << 20, MaxEncapsulationDepth: 1})
	if _, err := d.Write(wire); err != nil {
		t.Fatal(err)
	}
	if _, err := d.Next(); err == nil || err.(*FrameError).Kind != KindNestingLimit {
		t.Fatalf("want KindNestingLimit, got %v", err)
	}

	// Hand-built deep nesting must be rejected even without struct marshalling.
	inner, _ := Marshal(sampleReply())
	deep := inner
	for i := 0; i < DefaultMaxEncapsulationDepth+1; i++ {
		deep = wrapECM4(deep)
	}
	d3 := NewDecoder(nil)
	if _, err := d3.Write(deep); err != nil {
		t.Fatal(err)
	}
	if _, err := d3.Next(); err == nil || err.(*FrameError).Kind != KindNestingLimit {
		t.Fatalf("hand-built deep nesting: want KindNestingLimit, got %v", err)
	}
}

// wrapECM4 prepends a minimal valid IPv4/UDP type-8 encapsulation header.
func wrapECM4(payload []byte) []byte {
	out := make([]byte, 4+20+8+len(payload))
	out[0] = uint8(TypeEncapsulatedControl) << 4
	ip := out[4:]
	total := 20 + 8 + len(payload)
	ip[0] = 0x45
	ip[2] = byte(total >> 8)
	ip[3] = byte(total)
	ip[8] = 64
	ip[9] = protoUDP
	udp := ip[20:]
	udp[0], udp[1] = 0x2f, 0x91 // 12177
	udp[2], udp[3] = 0x10, 0xf6 // 4342
	udp[4] = byte((8 + len(payload)) >> 8)
	udp[5] = byte(8 + len(payload))
	copy(udp[8:], payload)
	return out
}

func TestMemoryLimitRejectsInflatedFrame(t *testing.T) {
	d := NewDecoder(&Config{MaxFrameBytes: 64})
	// A frame header claiming structure far beyond the budget.
	huge := make([]byte, 64)
	huge[0] = uint8(TypeMapReply) << 4
	huge[3] = 200 // record count
	n, err := d.Write(huge)
	if err != nil {
		t.Fatalf("first write within budget should succeed, got %v", err)
	}
	if n != 64 {
		t.Fatalf("wrote %d bytes", n)
	}
	// Next write crosses the ceiling and must fail before allocation growth.
	_, err = d.Write(make([]byte, 1))
	if err == nil || err.(*FrameError).Kind != KindMemoryLimit {
		t.Fatalf("want KindMemoryLimit, got %v", err)
	}
	if d.Buffered() > 64 {
		t.Fatal("decoder grew beyond its memory ceiling")
	}

	// A truncated frame filling the whole budget fails deterministically.
	d2 := NewDecoder(&Config{MaxFrameBytes: 32})
	prefix, _ := Marshal(sampleReply())
	if _, err := d2.Write(prefix[:32]); err != nil {
		t.Fatal(err)
	}
	if _, err := d2.Next(); err != nil && err.(*FrameError).Kind != KindMemoryLimit {
		t.Fatalf("want KindMemoryLimit on full-budget partial frame, got %v", err)
	}
}

func TestTrailingBytesRejected(t *testing.T) {
	base, _ := Marshal(sampleReply())
	trailing := append(append([]byte(nil), base...), 0x00, 0x00, 0x00, 0x00)
	if _, err := DecodeFrame(trailing); err == nil || err.(*FrameError).Kind != KindTrailingBytes {
		t.Fatalf("want KindTrailingBytes, got %v", err)
	}
}

func TestTruncatedECMHeaders(t *testing.T) {
	ecm, _ := Marshal(sampleECM(sampleReply(), false))
	for cut := 1; cut < len(ecm); cut++ {
		_, err := DecodeFrame(ecm[:cut])
		if err == nil {
			t.Fatalf("ECM prefix of %d bytes decoded", cut)
		}
	}

	// IP/UDP length fields lying about their payload.
	lie := append([]byte(nil), ecm...)
	binary.BigEndian.PutUint16(lie[4+2:4+4], uint16(len(lie)+50))
	if _, err := DecodeFrame(lie); err == nil {
		t.Fatal("inflated IP total length accepted")
	}

	// Non-UDP protocol.
	badProto := append([]byte(nil), ecm...)
	badProto[4+9] = 6
	if _, err := DecodeFrame(badProto); err == nil {
		t.Fatal("non-UDP outer protocol accepted")
	}
}

func TestFuzzNoPanic(t *testing.T) {
	if testing.Short() {
		t.Skip()
	}
	seeds := [][]byte{}
	for _, m := range []Message{
		sampleMapRequest(1), sampleReply(), sampleRegister(), sampleNotify(false),
		sampleECM(sampleReply(), false), sampleECM(sampleReply(), true),
	} {
		w, err := Marshal(m)
		if err != nil {
			t.Fatal(err)
		}
		seeds = append(seeds, w)
	}
	rng := newRng(0x5eed)
	for iter := 0; iter < 20000; iter++ {
		b := append([]byte(nil), seeds[rng.intn(len(seeds))]...)
		switch rng.intn(4) {
		case 0: // truncate
			b = b[:rng.intn(len(b)+1)]
		case 1: // append junk
			junk := make([]byte, rng.intn(32))
			rng.bytes(junk)
			b = append(b, junk...)
		case 2: // flip random bytes
			for k := 0; k < 1+rng.intn(4); k++ {
				b[rng.intn(len(b))] = byte(rng.intn(256))
			}
		case 3: // insert random bytes at random offset
			pos := rng.intn(len(b) + 1)
			ins := make([]byte, rng.intn(8))
			rng.bytes(ins)
			b = append(b[:pos], append(ins, b[pos:]...)...)
		}
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("panic on input %x: %v", b, r)
				}
			}()
			_, _ = DecodeFrame(b)
		}()
	}
}

// tiny deterministic PRNG so fuzzing does not depend on math/rand seeding.
type rng struct{ state uint64 }

func newRng(seed uint64) *rng { return &rng{state: seed | 1} }

func (r *rng) intn(n int) int {
	if n <= 0 {
		return 0
	}
	r.state ^= r.state << 13
	r.state ^= r.state >> 7
	r.state ^= r.state << 17
	return int(r.state % uint64(n))
}

func (r *rng) bytes(b []byte) {
	for i := range b {
		b[i] = byte(r.intn(256))
	}
}
