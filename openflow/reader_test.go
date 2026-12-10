package openflow

import (
	"bytes"
	"encoding/binary"
	"io"
	"math/rand"
	"testing"
)

func wireFrame(version byte, typ uint8, xid uint32, body []byte) []byte {
	out := make([]byte, HeaderLen+len(body))
	out[0] = version
	out[1] = typ
	binary.BigEndian.PutUint16(out[2:4], uint16(len(out)))
	binary.BigEndian.PutUint32(out[4:8], xid)
	copy(out[HeaderLen:], body)
	return out
}

func mpBody(selector, flags uint16, payload []byte) []byte {
	out := make([]byte, 8+len(payload))
	binary.BigEndian.PutUint16(out[0:2], selector)
	binary.BigEndian.PutUint16(out[2:4], flags)
	copy(out[8:], payload)
	return out
}

func flowModBody(match []byte) []byte {
	out := make([]byte, 36)
	return append(out, match...)
}

func oxmMatch(tlvs ...[]byte) []byte {
	tlv := bytes.Join(tlvs, nil)
	tlvLen := len(tlv)
	total := (4 + tlvLen + 7) &^ 7
	out := make([]byte, total)
	binary.BigEndian.PutUint16(out[0:2], MatchTypeOXM)
	binary.BigEndian.PutUint16(out[2:4], uint16(tlvLen))
	copy(out[4:], tlv)
	return out
}

// rawMatch wraps raw OXM bytes. declaredML is the exact value placed in the
// ofp_match length field, which counts the TLV bytes only.
func rawMatch(declaredML int, tlvBytes []byte) []byte {
	total := (4 + declaredML + 7) &^ 7
	out := make([]byte, total)
	binary.BigEndian.PutUint16(out[0:2], MatchTypeOXM)
	binary.BigEndian.PutUint16(out[2:4], uint16(declaredML))
	copy(out[4:], tlvBytes)
	return out
}

func tlv(class uint16, field uint8, hasMask bool, value, mask []byte) []byte {
	return tlvLen(class, field, hasMask, len(value), value, mask)
}

func tlvLen(class uint16, field uint8, hasMask bool, declared int, value, mask []byte) []byte {
	hm := field << 1
	if hasMask {
		hm |= 1
	}
	l := len(value)
	out := make([]byte, 4+l+len(mask))
	binary.BigEndian.PutUint16(out[0:2], class)
	out[2] = hm
	out[3] = byte(declared)
	copy(out[4:], value)
	copy(out[4+l:], mask)
	return out
}

type chunkReader struct {
	data []byte
	n    int
}

func (c *chunkReader) Read(p []byte) (int, error) {
	if len(c.data) == 0 {
		return 0, io.EOF
	}
	n := c.n
	if n > len(p) {
		n = len(p)
	}
	if n > len(c.data) {
		n = len(c.data)
	}
	copy(p, c.data[:n])
	c.data = c.data[n:]
	return n, nil
}

type decoded struct {
	typ uint8
	xid uint32
	raw []byte
	mp  *Multipart
	err error
}

func drain(t *testing.T, r io.Reader, opts ...Option) []decoded {
	t.Helper()
	rd := NewReader(r, opts...)
	var got []decoded
	for {
		f, err := rd.Next()
		if err == io.EOF {
			return got
		}
		if err != nil {
			t.Fatalf("unexpected fatal error: %v", err)
		}
		got = append(got, decoded{f.Type, f.XID, append([]byte(nil), f.Raw...), f.MP, f.Err})
	}
}

func sampleStream() []byte {
	var b bytes.Buffer
	b.Write(wireFrame(Version13, 0, 1, nil))
	b.Write(wireFrame(Version13, 2, 2, make([]byte, 100)))

	match := oxmMatch(
		tlv(OXMClassOpenFlow, 0, false, []byte{1, 2, 3, 4}, nil),
		tlv(OXMClassOpenFlow, 11, true, []byte{10, 0, 0, 1}, []byte{255, 0, 0, 0}),
		tlv(OXMClassOpenFlow, 5, false, []byte{0x08, 0x00}, nil),
	)
	b.Write(wireFrame(Version13, OFPTFlowMod, 7, flowModBody(match)))

	payloads := [][]byte{{0xaa}, {0xbb, 0xcc}, make([]byte, 70)}
	for i, p := range payloads {
		flags := OFPMPFMore
		if i == len(payloads)-1 {
			flags = 0
		}
		b.Write(wireFrame(Version13, OFPTMultipartReply, 99, mpBody(OFPMPFlow, flags, p)))
	}
	b.Write(wireFrame(Version13, 3, 3, []byte("echo-data-1234567890")))
	return b.Bytes()
}

type randChunk struct {
	rng *rand.Rand
	in  *chunkReader
}

func (r *randChunk) Read(p []byte) (int, error) {
	r.in.n = 1 + r.rng.Intn(32)
	return r.in.Read(p)
}

func TestSplitEquivalence(t *testing.T) {
	stream := sampleStream()
	want := drain(t, bytes.NewReader(stream))

	for size := 1; size <= 9; size++ {
		got := drain(t, &chunkReader{data: append([]byte(nil), stream...), n: size})
		if len(got) != len(want) {
			t.Fatalf("chunk %d: got %d frames, want %d", size, len(got), len(want))
		}
		for i := range want {
			if !bytes.Equal(got[i].raw, want[i].raw) ||
				got[i].typ != want[i].typ || got[i].xid != want[i].xid ||
				got[i].err != want[i].err {
				t.Fatalf("chunk %d frame %d mismatch", size, i)
			}
			if (got[i].mp == nil) != (want[i].mp == nil) {
				t.Fatalf("chunk %d frame %d multipart mismatch", size, i)
			}
		}
	}

	rng := rand.New(rand.NewSource(1))
	for iter := 0; iter < 50; iter++ {
		rd := NewReader(&randChunk{rng: rng, in: &chunkReader{data: append([]byte(nil), stream...), n: 1}})
		for i := range want {
			f, err := rd.Next()
			if err != nil {
				t.Fatalf("random split iter %d: %v", iter, err)
			}
			if !bytes.Equal(f.Raw, want[i].raw) {
				t.Fatalf("random split iter %d frame %d raw mismatch", iter, i)
			}
		}
	}
}

func TestBadLengthFatal(t *testing.T) {
	bad := make([]byte, HeaderLen)
	bad[0] = Version13
	bad[1] = 2
	binary.BigEndian.PutUint16(bad[2:4], 4)
	rd := NewReader(bytes.NewReader(bad))
	if _, err := rd.Next(); err != ErrBadLength {
		t.Fatalf("want ErrBadLength, got %v", err)
	}
}

func TestVersionCheck(t *testing.T) {
	frame := wireFrame(5, 0, 1, nil)
	if _, err := NewReader(bytes.NewReader(frame)).Next(); err != ErrBadVersion {
		t.Fatalf("want ErrBadVersion, got %v", err)
	}
	f, err := NewReader(bytes.NewReader(frame), WithLenientVersion()).Next()
	if err != nil || f.Type != 0 {
		t.Fatalf("lenient version failed: %v", err)
	}
}

func TestTruncatedStream(t *testing.T) {
	frame := wireFrame(Version13, 2, 1, make([]byte, 50))
	rd := NewReader(bytes.NewReader(frame[:20]))
	if _, err := rd.Next(); err.Error() != ErrTruncated.Error() {
		t.Fatalf("want ErrTruncated, got %v", err)
	}
}

func TestOXMValidation(t *testing.T) {
	cases := []struct {
		name  string
		match []byte
		want  error
	}{
		{"ok", oxmMatch(tlv(OXMClassOpenFlow, 0, false, []byte{1, 2, 3, 4}, nil)), nil},
		{
			"tlv overrun",
			oxmMatch(tlv(OXMClassOpenFlow, 0, false, []byte{1, 2, 3, 4}, nil))[:6],
			ErrMatchLen,
		},
		{
			"declared length past area",
			func() []byte {
				m := oxmMatch(tlv(OXMClassOpenFlow, 0, false, []byte{1, 2, 3, 4}, nil))
				binary.BigEndian.PutUint16(m[2:4], uint16(len(m)+8))
				return m
			}(),
			ErrMatchLen,
		},
		{
			"nonzero padding",
			func() []byte {
				m := oxmMatch(tlv(OXMClassOpenFlow, 0, false, []byte{1, 2, 3, 4}, nil))
				m[len(m)-1] = 0x7
				return m
			}(),
			ErrMatchLen,
		},
		{
			"mask on non-maskable",
			rawMatch(12, []byte{
				0x80, 0x00, // class
				0x01, // field 0, hasmask
				0x04, // canonical length 4; payload is value(4)+mask(4)
				0x01, 0x02, 0x03, 0x04,
				0x00, 0x00, 0x00, 0x01,
			}),
			ErrOXMMask,
		},
		{
			"canonical length mismatch",
			oxmMatch(tlv(OXMClassOpenFlow, 0, false, []byte{1, 2}, nil)),
			ErrOXMLength,
		},
		{
			"zero oxm length",
			oxmMatch(func() []byte {
				b := make([]byte, 4)
				binary.BigEndian.PutUint16(b[0:2], OXMClassOpenFlow)
				return b
			}()),
			ErrOXMLength,
		},
		{
			"forged length past area",
			rawMatch(250, []byte{
				0x00, 0x01, // NXM class (no table)
				0x00, 0xfa, // field 0, no mask, length 250
				0x01, 0x02, 0x03, 0x04,
			}),
			ErrOXMTruncated,
		},
		{
			"unknown match type",
			func() []byte {
				m := oxmMatch()
				binary.BigEndian.PutUint16(m[0:2], 99)
				return m
			}(),
			ErrMatchType,
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			frame := wireFrame(Version13, OFPTFlowMod, 1, flowModBody(tc.match))
			f, err := NewReader(bytes.NewReader(frame)).Next()
			if err != nil {
				t.Fatalf("fatal: %v", err)
			}
			if f.Err != tc.want {
				t.Fatalf("want %v, got %v", tc.want, f.Err)
			}
		})
	}
}

func TestUnknownOXMField(t *testing.T) {
	m := rawMatch(6, []byte{
		0x80, 0x00,
		77 << 1, // field 77, no mask
		0x02,
		0x01, 0x02, // 2 value bytes completing the 6-byte TLV
	})
	frame := wireFrame(Version13, OFPTFlowMod, 1, flowModBody(m))

	f, err := NewReader(bytes.NewReader(frame)).Next()
	if err != nil || f.Err != ErrOXMUnknown {
		t.Fatalf("strict: want ErrOXMUnknown, got err=%v frameErr=%v", err, f.Err)
	}
	f, err = NewReader(bytes.NewReader(frame), WithLenientOXM()).Next()
	if err != nil || f.Err != nil {
		t.Fatalf("lenient: want clean frame, got err=%v frameErr=%v", err, f.Err)
	}
}
