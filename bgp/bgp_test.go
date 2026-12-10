package bgp

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math/rand"
	"reflect"
	"testing"
)

// hdr wraps a body in a BGP header.
func hdr(typ Type, body []byte) []byte {
	out := make([]byte, HeaderLen+len(body))
	copy(out, marker[:])
	binary.BigEndian.PutUint16(out[16:18], uint16(len(out)))
	out[18] = byte(typ)
	copy(out[HeaderLen:], body)
	return out
}

func sampleOpen() Open {
	return Open{
		Version:  4,
		AS:       65001,
		HoldTime: 90,
		RouterID: [4]byte{192, 0, 2, 1},
		Params: []OpenParam{
			{Type: 2, Value: []byte{1, 4, 0, 1, 0, 1, 65, 4, 0, 0, 0, 1}},
		},
	}
}

func sampleUpdate() Update {
	return Update{
		Withdrawn: []Prefix{IPv4Prefix(24, 203, 0, 113, 0)},
		Attrs: []PathAttr{
			{Flags: FlagTransitive, Code: AttrOrigin, Value: OriginIGP},
			{Flags: FlagTransitive, Code: AttrASPath, Value: ASPath{
				{Type: 2, ASNs: []uint32{65001, 65002, 65003}},
			}},
			{Flags: 0, Code: AttrNextHop, Value: NextHop{192, 0, 2, 1}},
			{Flags: FlagOptional, Code: AttrMED, Value: MED(100)},
			{Flags: 0, Code: AttrLocalPref, Value: LocalPref(200)},
			{Flags: FlagOptional | FlagTransitive, Code: AttrCommunities,
				Value: Communities{0xffff0001, 65001 << 16}},
			{Flags: FlagOptional, Code: AttrMPReachNLRI, Value: MPReach{
				AFI: 2, SAFI: 1,
				NextHop: []byte{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
				NLRI:    []Prefix{{Bits: 32, Size: 16, Addr: [16]byte{0x20, 0x01, 0x0d, 0xb8}}},
			}},
			{Flags: FlagOptional | FlagTransitive | FlagPartial, Code: 99,
				Value: RawAttr{0xde, 0xad, 0xbe, 0xef}},
		},
		NLRI: []Prefix{
			IPv4Prefix(8, 10, 0, 0, 0),
			IPv4Prefix(16, 172, 16, 0, 0),
			IPv4Prefix(25, 198, 51, 100, 128),
		},
	}
}

func sampleNotification() Notification {
	return Notification{Code: 6, Subcode: 4, Data: []byte("admin reset")}
}

func streamOf(t *testing.T, msgs ...Message) []byte {
	t.Helper()
	var out []byte
	for _, m := range msgs {
		b, err := Marshal(m)
		if err != nil {
			t.Fatalf("Marshal(%T): %v", m, err)
		}
		out = append(out, b...)
	}
	return out
}

func TestRoundTrip(t *testing.T) {
	msgs := []Message{sampleOpen(), sampleUpdate(), sampleNotification(), Keepalive{}}
	for _, m := range msgs {
		wire, err := Marshal(m)
		if err != nil {
			t.Fatalf("Marshal(%T): %v", m, err)
		}
		dec, err := Decode(wire)
		if err != nil {
			t.Fatalf("Decode(%T): %v", m, err)
		}
		if !reflect.DeepEqual(m, dec) {
			t.Fatalf("round trip mismatch for %T:\n got %#v\nwant %#v", m, dec, m)
		}
		wire2, err := Marshal(dec)
		if err != nil {
			t.Fatalf("re-Marshal(%T): %v", m, err)
		}
		if !bytes.Equal(wire, wire2) {
			t.Fatalf("byte-level round trip mismatch for %T", m)
		}
	}
}

func TestStreamDecode(t *testing.T) {
	msgs := []Message{sampleOpen(), sampleUpdate(), Keepalive{}, sampleNotification(), Keepalive{}}
	d := NewDecoder()
	got, err := d.Feed(streamOf(t, msgs...))
	if err != nil {
		t.Fatalf("Feed: %v", err)
	}
	if !reflect.DeepEqual(msgs, got) {
		t.Fatalf("decoded messages differ:\n got %#v\nwant %#v", got, msgs)
	}
	if d.Buffered() != 0 {
		t.Fatalf("decoder holds %d leftover bytes", d.Buffered())
	}
}

func TestOpenCapabilities(t *testing.T) {
	o := sampleOpen()
	caps, err := o.Params[0].Capabilities()
	if err != nil {
		t.Fatalf("Capabilities: %v", err)
	}
	if len(caps) != 2 || caps[0].Code != 1 || caps[1].Code != 65 {
		t.Fatalf("unexpected capabilities: %#v", caps)
	}
}

func TestMalformed(t *testing.T) {
	validUpdate := hdr(UpdateMsg, mustBody(t, sampleUpdate()))

	corrupt := func(b []byte, off int, v byte) []byte {
		c := append([]byte(nil), b...)
		c[off] = v
		return c
	}

	// updateWithAttrs builds an UPDATE whose attribute block is attrs.
	updateWithAttrs := func(withdrawn, attrs, nlri []byte) []byte {
		body := binary.BigEndian.AppendUint16(nil, uint16(len(withdrawn)))
		body = append(body, withdrawn...)
		body = binary.BigEndian.AppendUint16(body, uint16(len(attrs)))
		body = append(body, attrs...)
		return hdr(UpdateMsg, append(body, nlri...))
	}

	cases := []struct {
		name string
		data []byte
		want error
	}{
		{"bad marker", corrupt(hdr(KeepaliveMsg, nil), 3, 0x00), ErrMarker},
		{"length too small", func() []byte {
			b := hdr(KeepaliveMsg, nil)
			binary.BigEndian.PutUint16(b[16:18], 18)
			return b
		}(), ErrLength},
		{"length too large", func() []byte {
			b := hdr(KeepaliveMsg, nil)
			binary.BigEndian.PutUint16(b[16:18], 4097)
			return b
		}(), ErrLength},
		{"unknown type", hdr(77, nil), ErrType},
		{"keepalive with body", hdr(KeepaliveMsg, []byte{0}), ErrLength},
		{"open truncated", hdr(OpenMsg, []byte{4, 0, 1}), ErrTruncated},
		{"open param overrun", func() []byte {
			body := []byte{4, 0, 1, 0, 90, 1, 2, 3, 4, 200} // opt len 200, no params
			return hdr(OpenMsg, body)
		}(), ErrLength},
		{"notification truncated", hdr(NotificationMsg, []byte{6}), ErrTruncated},
		{"update withdrawn overrun", hdr(UpdateMsg, []byte{0xff, 0xff, 0, 0}), ErrLength},
		{"update lengths overflow", hdr(UpdateMsg,
			[]byte{0, 0, 0xff, 0xff, 1, 2, 3}), ErrLength},
		{"update attr truncated", hdr(UpdateMsg, []byte{0, 0, 0, 1, 0x40}), ErrTruncated},
		{"attr reserved flags", updateWithAttrs(nil,
			[]byte{0x41, 1, 1, 0}, nil), ErrAttrFlags},
		{"attr extended contradiction", updateWithAttrs(nil,
			[]byte{0x50, 1, 0}, nil), ErrAttrLength},
		{"attr length overrun", updateWithAttrs(nil,
			[]byte{0x40, 1, 9, 0}, nil), ErrAttrLength},
		{"attr extended overrun", updateWithAttrs(nil,
			[]byte{0x50, 1, 0xff, 0xff, 0}, nil), ErrAttrLength},
		{"duplicate origin", updateWithAttrs(nil,
			[]byte{0x40, 1, 1, 0, 0x40, 1, 1, 1}, nil), ErrDuplicateAttr},
		{"bad origin value", updateWithAttrs(nil,
			[]byte{0x40, 1, 1, 9}, nil), ErrAttrValue},
		{"aspath truncated", updateWithAttrs(nil,
			[]byte{0x40, 2, 3, 2, 5, 0}, nil), ErrTruncated},
		{"prefix bits too large", updateWithAttrs(nil, nil,
			[]byte{33, 0, 0, 0, 0, 0}), ErrPrefixLen},
		{"prefix truncated", updateWithAttrs(nil, nil,
			[]byte{24, 10, 0}), ErrTruncated},
		{"withdrawn prefix bits too large", updateWithAttrs(
			[]byte{40, 0, 0, 0, 0, 0}, nil, nil), ErrPrefixLen},
		{"missing mandatory attrs", updateWithAttrs(nil, nil,
			[]byte{8, 10}), ErrMissingAttr},
		{"missing next hop", updateWithAttrs(nil,
			[]byte{0x40, 1, 1, 0, 0x40, 2, 0}, []byte{8, 10}), ErrMissingAttr},
		{"mp reach bits beyond v6", updateWithAttrs(nil,
			[]byte{0x80, 14, 6, 0, 2, 1, 0, 0, 200}, nil), ErrPrefixLen},
		{"valid update still parses", validUpdate, nil},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			d := NewDecoder()
			_, err := d.Feed(tc.data)
			if tc.want == nil {
				if err != nil {
					t.Fatalf("unexpected error: %v", err)
				}
				return
			}
			if !errors.Is(err, tc.want) {
				t.Fatalf("got error %v, want %v", err, tc.want)
			}
			// Sticky: every subsequent feed reports the same error.
			if _, err2 := d.Feed([]byte{0, 1, 2}); !errors.Is(err2, tc.want) {
				t.Fatalf("sticky error mismatch: %v", err2)
			}
		})
	}
}

func mustBody(t *testing.T, m Message) []byte {
	t.Helper()
	b, err := m.marshalBody()
	if err != nil {
		t.Fatalf("marshalBody: %v", err)
	}
	return b
}

// TestNoPanicGarbage feeds deterministic pseudo-random garbage and
// mutated valid streams; any panic fails the test.
func TestNoPanicGarbage(t *testing.T) {
	rng := rand.New(rand.NewSource(42))
	valid := streamOf(t, sampleOpen(), sampleUpdate(), sampleNotification(), Keepalive{})
	for i := 0; i < 2000; i++ {
		var data []byte
		switch i % 3 {
		case 0: // pure random
			data = make([]byte, 1+rng.Intn(300))
			rng.Read(data)
		case 1: // random with valid marker and plausible header
			data = make([]byte, HeaderLen+rng.Intn(300))
			rng.Read(data)
			copy(data, marker[:])
			ln := HeaderLen + rng.Intn(len(data)-HeaderLen+1)
			binary.BigEndian.PutUint16(data[16:18], uint16(ln))
			data[18] = byte(1 + rng.Intn(4))
		default: // mutated valid stream
			data = append([]byte(nil), valid...)
			for j := 0; j < 1+rng.Intn(8); j++ {
				data[rng.Intn(len(data))] = byte(rng.Intn(256))
			}
		}
		d := NewDecoder()
		for off := 0; off < len(data); {
			n := 1 + rng.Intn(37)
			if off+n > len(data) {
				n = len(data) - off
			}
			if _, err := d.Feed(data[off : off+n]); err != nil {
				break
			}
			off += n
		}
	}
}

func TestBufferLimit(t *testing.T) {
	// A declared 65535-byte extended message dribbled past the 4 KiB cap.
	d := NewDecoder(WithMaxMessageSize(0xffff), WithMaxBufferSize(4096))
	head := hdr(UpdateMsg, nil)
	binary.BigEndian.PutUint16(head[16:18], 0xffff)
	if _, err := d.Feed(head[:HeaderLen]); err != nil {
		t.Fatalf("header alone should be accepted: %v", err)
	}
	if _, err := d.Feed(make([]byte, 5000)); !errors.Is(err, ErrBufferOverflow) {
		t.Fatalf("got %v, want ErrBufferOverflow", err)
	}
}

func TestDefaultLimits(t *testing.T) {
	d := NewDecoder()
	if d.maxMsg != MaxMessageLen {
		t.Fatalf("default max message = %d, want %d", d.maxMsg, MaxMessageLen)
	}
	if d.maxBuf != DefaultMaxBuffer || DefaultMaxBuffer > 4<<20 {
		t.Fatalf("default buffer ceiling = %d", d.maxBuf)
	}
	// An 8 MiB stream of valid messages must not trip the 4 MiB ceiling:
	// buffering stays bounded because complete messages are consumed.
	chunk := streamOf(t, sampleUpdate(), Keepalive{}, sampleUpdate(), Keepalive{})
	for fed := 0; fed < 8<<20; fed += len(chunk) {
		if _, err := d.Feed(chunk); err != nil {
			t.Fatalf("feed at %d bytes: %v", fed, err)
		}
		if d.Buffered() >= MaxMessageLen {
			t.Fatalf("buffer grew to %d bytes", d.Buffered())
		}
	}
}

func TestDecodeTrailingBytes(t *testing.T) {
	wire := streamOf(t, Keepalive{})
	if _, err := Decode(append(wire, 0)); !errors.Is(err, ErrLength) {
		t.Fatalf("got %v, want ErrLength", err)
	}
	if _, err := Decode(wire[:HeaderLen-1]); !errors.Is(err, ErrTruncated) {
		t.Fatalf("got %v, want ErrTruncated", err)
	}
}
