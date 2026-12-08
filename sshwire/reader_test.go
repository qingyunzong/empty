package sshwire

import (
	"bytes"
	"errors"
	"math/rand"
	"testing"
)

// buildFrame wraps payload in a valid RFC 4253 packet using deterministic
// padding bytes so tests can check exact separation.
func buildFrame(payload []byte, blockSize int, pad ...byte) []byte {
	padLen := 4
	for (4+1+len(payload)+padLen)%blockSize != 0 {
		padLen++
	}
	out := make([]byte, 0, 5+len(payload)+padLen)
	var hdr [4]byte
	putBE32(hdr[:], uint32(1+len(payload)+padLen))
	out = append(out, hdr[:]...)
	packetLength := 1 + len(payload) + padLen
	if blockSize > 1 && (4+packetLength)%blockSize != 0 {
		panic("test helper misaligned")
	}
	out = append(out, byte(padLen))
	out = append(out, payload...)
	for i := 0; i < padLen; i++ {
		if len(pad) > 0 {
			out = append(out, pad[i%len(pad)])
		} else {
			out = append(out, 0xab)
		}
	}
	return out
}

func putBE32(b []byte, v uint32) {
	b[0] = byte(v >> 24)
	b[1] = byte(v >> 16)
	b[2] = byte(v >> 8)
	b[3] = byte(v)
}

func be32(b []byte) uint32 {
	return uint32(b[0])<<24 | uint32(b[1])<<16 | uint32(b[2])<<8 | uint32(b[3])
}

func feedFragments(t *testing.T, r *Reader, data []byte, maxChunk int) {
	t.Helper()
	rng := rand.New(rand.NewSource(1))
	for len(data) > 0 {
		n := 1 + rng.Intn(maxChunk)
		if n > len(data) {
			n = len(data)
		}
		written, err := r.Write(data[:n])
		if err != nil || written != n {
			t.Fatalf("Write(%d): n=%d err=%v", n, written, err)
		}
		data = data[n:]
	}
}

func TestVersionAndPacketByteAtATime(t *testing.T) {
	stream := []byte("SSH-2.0-OpenSSH_9.6\r\n")
	frame := buildFrame([]byte{MsgKEXInit, 1, 2, 3}, 8)
	stream = append(stream, frame...)
	stream = append(stream, buildFrame([]byte{MsgNewKeys}, 8)...)

	r, err := NewReader(WithBlockSize(8), WithBufferSize(128))
	if err != nil {
		t.Fatal(err)
	}
	feedFragments(t, r, stream, 1)

	pk, err := r.NextPacket()
	if err != nil {
		t.Fatalf("first packet: %v", err)
	}
	v, ok := r.Version()
	if !ok || v.Proto != "2.0" || v.Software != "OpenSSH_9.6" || v.Raw != "SSH-2.0-OpenSSH_9.6" {
		t.Fatalf("bad version: %+v ok=%v", v, ok)
	}
	if pk.Type != MsgKEXInit || !bytes.Equal(pk.Payload, []byte{MsgKEXInit, 1, 2, 3}) {
		t.Fatalf("bad payload: %v", pk.Payload)
	}
	if len(pk.Padding) < 4 || !bytes.Equal(pk.Padding, bytes.Repeat([]byte{0xab}, len(pk.Padding))) {
		t.Fatalf("bad padding: %v", pk.Padding)
	}
	if pk.Sequence != 0 || r.Sequence() != 1 {
		t.Fatalf("sequence: %d next=%d", pk.Sequence, r.Sequence())
	}
	pk2, err := r.NextPacket()
	if err != nil {
		t.Fatalf("second packet: %v", err)
	}
	if pk2.Type != MsgNewKeys || pk2.Sequence != 1 {
		t.Fatalf("bad second packet: %+v", pk2)
	}
	if _, err = r.NextPacket(); !errors.Is(err, ErrTruncated) {
		t.Fatalf("want truncated, got %v", err)
	}
}

func TestVersionLFOnlyAndPreBanner(t *testing.T) {
	stream := []byte("pre-banner compat line\nSSH-2.0-mid srv comment\n")
	r, _ := NewReader(WithBufferSize(128))
	if _, err := r.Write(stream); err != nil {
		t.Fatal(err)
	}
	if _, err := r.NextPacket(); !errors.Is(err, ErrTruncated) {
		t.Fatalf("want truncated after version, got %v", err)
	}
	v, _ := r.Version()
	if v.Software != "mid" || v.Comment != "srv comment" {
		t.Fatalf("parse: %+v", v)
	}

	strict, _ := NewReader(WithRejectPreBannerLines(), WithBufferSize(128))
	if _, err := strict.Write(stream); err != nil {
		t.Fatal(err)
	}
	if _, err := strict.NextPacket(); !errors.Is(err, ErrMalformedVersion) {
		t.Fatalf("want malformed, got %v", err)
	}
	if strict.Err() == nil || strict.state != stateFailed {
		t.Fatal("reader must stay failed")
	}
}

func TestVersionOverlongFlood(t *testing.T) {
	long := bytes.Repeat([]byte("A"), MaxVersionLine+10)
	r, _ := NewReader(WithBufferSize(4096))
	if _, err := r.Write(long); err != nil {
		t.Fatal(err)
	}
	_, err := r.NextPacket()
	if !errors.Is(err, ErrVersionTooLong) {
		t.Fatalf("want too long unterminated, got %v", err)
	}

	terminated := append(bytes.Repeat([]byte("A"), MaxVersionLine), '\n')
	r2, _ := NewReader(WithBufferSize(4096))
	_, _ = r2.Write(terminated)
	if _, err := r2.NextPacket(); !errors.Is(err, ErrVersionTooLong) {
		t.Fatalf("want too long terminated, got %v", err)
	}

	exact := append([]byte("SSH-2.0-x"), bytes.Repeat([]byte("k"), MaxVersionLine-11)...)
	exact = append(exact, '\r', '\n')
	if len(exact) != MaxVersionLine {
		t.Fatalf("seed len %d", len(exact))
	}
	r3, _ := NewReader(WithBufferSize(4096))
	_, _ = r3.Write(exact)
	if _, err := r3.NextPacket(); !errors.Is(err, ErrTruncated) {
		t.Fatalf("255-byte line must be accepted, got %v", err)
	}
}

func TestMalformedVersions(t *testing.T) {
	cases := [][]byte{
		[]byte("SSH-2.0\r\n"),
		[]byte("SSH-2.0-\r\n"),
		[]byte("SSH-\r\n"),
		[]byte("SSH-1.5-x\r\n"), // valid tokens, proto 1.5 still parses structurally
		[]byte("SSH-2.0-bad name\r\n"),
	}
	want := []bool{true, true, true, false, false}
	for i, line := range cases {
		r, _ := NewReader(WithBufferSize(256))
		_, _ = r.Write(line)
		_, err := r.NextPacket()
		gotBad := errors.Is(err, ErrMalformedVersion)
		if gotBad != want[i] {
			t.Fatalf("case %d %q: want bad=%v got %v", i, line, want[i], err)
		}
	}
}

func TestPaddingLengthDefects(t *testing.T) {
	base := buildFrame([]byte{1, 2, 3, 4, 5}, 8)
	tamper := func(mod func([]byte)) []byte {
		cp := append([]byte(nil), base...)
		mod(cp)
		return cp
	}
	cases := map[string][]byte{
		"pad<4": tamper(func(b []byte) { b[4] = 3 }),
		"pad>=len": tamper(func(b []byte) {
			pl := int(be32(b[:4]))
			b[4] = byte(pl)
		}),
	}
	for name, frame := range cases {
		r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8), WithBufferSize(256))
		_, _ = r.Write(frame)
		_, err := r.NextPacket()
		if !errors.Is(err, ErrBadPaddingLength) {
			t.Fatalf("%s: want bad padding, got %v", name, err)
		}
	}
}

func TestLengthAndBlockDefects(t *testing.T) {
	t.Run("truncated header", func(t *testing.T) {
		r, _ := NewReader(WithBinaryOnly())
		_, _ = r.Write([]byte{0, 1})
		if _, err := r.NextPacket(); !errors.Is(err, ErrTruncated) {
			t.Fatal(err)
		}
	})
	t.Run("truncated body", func(t *testing.T) {
		f := buildFrame([]byte{1}, 8)
		r, _ := NewReader(WithBinaryOnly())
		_, _ = r.Write(f[:len(f)-2])
		if _, err := r.NextPacket(); !errors.Is(err, ErrTruncated) {
			t.Fatal(err)
		}
		_, _ = r.Write(f[len(f)-2:])
		pk, err := r.NextPacket()
		if err != nil || pk.Type != 1 {
			t.Fatalf("resume failed: %v %+v", err, pk)
		}
	})
	t.Run("length over cap", func(t *testing.T) {
		f := buildFrame([]byte{1}, 8)
		putBE32(f[:4], MaxPacketLength+1)
		r, _ := NewReader(WithBinaryOnly())
		_, _ = r.Write(f)
		if _, err := r.NextPacket(); !errors.Is(err, ErrPacketTooLong) {
			t.Fatal(err)
		}
	})
	t.Run("reserved high bit", func(t *testing.T) {
		f := buildFrame([]byte{1}, 8)
		f[0] = 0x80
		r, _ := NewReader(WithBinaryOnly())
		_, _ = r.Write(f)
		if _, err := r.NextPacket(); !errors.Is(err, ErrPacketTooLong) {
			t.Fatal(err)
		}
	})
	t.Run("block misalignment", func(t *testing.T) {
		f := buildFrame([]byte{1, 2, 3}, 1) // built without alignment
		r, _ := NewReader(WithBinaryOnly(), WithBlockSize(8))
		_, _ = r.Write(f)
		if _, err := r.NextPacket(); !errors.Is(err, ErrBadBlockSize) {
			t.Fatal(err)
		}
	})
}

func TestBufferWrapAroundNoLoss(t *testing.T) {
	// Tiny buffer forces repeated compaction while many packets concatenate.
	r, _ := NewReader(WithBinaryOnly(), WithBufferSize(64))
	const count = 500
	var stream []byte
	payloads := make([][]byte, count)
	for i := 0; i < count; i++ {
		p := []byte{MsgIgnore, byte(i), byte(i >> 8), byte(i >> 16)}
		payloads[i] = p
		stream = append(stream, buildFrame(p, 1)...)
	}
	feedFragments(t, r, stream, 3)
	for i := 0; i < count; i++ {
		pk, err := r.NextPacket()
		if err != nil {
			t.Fatalf("packet %d: %v", i, err)
		}
		if !bytes.Equal(pk.Payload, payloads[i]) {
			t.Fatalf("packet %d mismatch: %v", i, pk.Payload)
		}
		if pk.Sequence != uint32(i) {
			t.Fatalf("seq %d", pk.Sequence)
		}
	}
	if r.Buffered() != 0 {
		t.Fatalf("leftover: %d", r.Buffered())
	}
}

func TestSplitPacketsOneShot(t *testing.T) {
	var stream []byte
	for i := 0; i < 10; i++ {
		stream = append(stream, buildFrame([]byte{MsgDebug, byte(i)}, 1)...)
	}
	trailer := []byte{0, 0, 0}
	stream = append(stream, trailer...)
	pkts, rem, err := SplitPackets(stream)
	if err != nil || len(pkts) != 10 || !bytes.Equal(rem, trailer) {
		t.Fatalf("pkts=%d rem=%v err=%v", len(pkts), rem, err)
	}
}

func TestMACSkipping(t *testing.T) {
	f := buildFrame([]byte{MsgNewKeys}, 8)
	mac := []byte{1, 2, 3, 4, 5, 6}
	stream := append(f, mac...)
	r, _ := NewReader(WithBinaryOnly(), WithMACLength(6))
	_, _ = r.Write(stream)
	pk, err := r.NextPacket()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(pk.MAC, mac) {
		t.Fatalf("mac: %v", pk.MAC)
	}
}
