package hsrpv2

import (
	"bytes"
	"errors"
	"net/netip"
	"reflect"
	"testing"
)

func helloFrame() *Frame {
	return &Frame{
		Version:    Version,
		Opcode:     OpcodeHello,
		State:      StateActive,
		IPVersion:  IPVersion4,
		Group:      1,
		Identifier: [6]byte{0xaa, 0xbb, 0xcc, 0x00, 0x02, 0x10},
		Priority:   150,
		Hellotime:  3,
		Holdtime:   10,
		VirtualIP:  netip.MustParseAddr("192.168.12.254"),
	}
}

func fullFrameV6() *Frame {
	return &Frame{
		Version:    Version,
		Opcode:     OpcodeHello,
		State:      StateSpeak,
		IPVersion:  IPVersion6,
		Group:      4095,
		Identifier: [6]byte{0x00, 0x11, 0x22, 0x33, 0x44, 0x55},
		Priority:   110,
		Hellotime:  1,
		Holdtime:   3,
		VirtualIP:  netip.MustParseAddr("fd00::254"),
		TLVs: []TLV{
			{Type: TLVGroupState, Value: GroupState{Version: Version, Opcode: OpcodeHello, IPVersion: IPVersion6, State: StateSpeak}},
			{Type: TLVInterfaceState, Value: InterfaceState{ActiveGroups: 7, PassiveGroups: 120}},
			{Type: TLVTextAuth, Value: TextAuth{Key: [8]byte{'s', 'e', 'c', 'r', 'e', 't', 'k', '1'}}},
			{Type: TLVMD5Auth, Value: MD5Auth{KeyID: 42, Digest: [16]byte{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}}},
		},
	}
}

func resignFrame() *Frame {
	return &Frame{
		Version:   Version,
		Opcode:    OpcodeResign,
		State:     StateStandby,
		IPVersion: IPVersion4,
		Group:     300,
		Priority:  90,
		Hellotime: 3,
		Holdtime:  10,
		VirtualIP: netip.MustParseAddr("10.0.0.1"),
		TLVs: []TLV{
			{Type: TLVMD5Auth, Value: MD5Auth{KeyID: 1}},
		},
	}
}

func TestRoundTrip(t *testing.T) {
	frames := []*Frame{helloFrame(), fullFrameV6(), resignFrame()}
	for _, f := range frames {
		pkt, err := Marshal(f)
		if err != nil {
			t.Fatalf("Marshal: %v", err)
		}
		got, err := Decode(pkt)
		if err != nil {
			t.Fatalf("Decode: %v", err)
		}
		if !reflect.DeepEqual(got, f) {
			t.Fatalf("round trip mismatch:\n got %+v\nwant %+v", got, f)
		}
		pkt2, err := got.MarshalBinary()
		if err != nil {
			t.Fatalf("MarshalBinary: %v", err)
		}
		if !bytes.Equal(pkt2, pkt) {
			t.Fatalf("re-encode mismatch:\n got %x\nwant %x", pkt2, pkt)
		}
	}
}

func mustMarshal(t *testing.T, f *Frame) []byte {
	t.Helper()
	pkt, err := Marshal(f)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	return pkt
}

// mutate returns a copy of pkt with fn applied.
func mutate(pkt []byte, fn func(b []byte)) []byte {
	b := bytes.Clone(pkt)
	fn(b)
	return b
}

func TestDecodeRejectsMalformed(t *testing.T) {
	hello := mustMarshal(t, helloFrame())
	v6 := mustMarshal(t, fullFrameV6())

	cases := []struct {
		name string
		pkt  []byte
		want error
	}{
		{"empty", nil, ErrTruncated},
		{"short header", hello[:10], ErrTruncated},
		{"header only no virtual IP", hello[:headerLen], ErrTruncated},
		{"virtual IP partially present", hello[:headerLen+2], ErrTruncated},
		{"bad version 1", mutate(hello, func(b []byte) { b[0] = 1 }), ErrInvalidVersion},
		{"bad version 3", mutate(hello, func(b []byte) { b[0] = 3 }), ErrInvalidVersion},
		{"bad opcode", mutate(hello, func(b []byte) { b[1] = 3 }), ErrInvalidOpcode},
		{"bad opcode 255", mutate(hello, func(b []byte) { b[1] = 255 }), ErrInvalidOpcode},
		{"bad state 3", mutate(hello, func(b []byte) { b[2] = 3 }), ErrInvalidState},
		{"bad state 17", mutate(hello, func(b []byte) { b[2] = 17 }), ErrInvalidState},
		{"bad ip version", mutate(hello, func(b []byte) { b[3] = 5 }), ErrInvalidIPVersion},
		{"group out of range", mutate(hello, func(b []byte) { b[4], b[5] = 0x10, 0x00 }), ErrGroupRange},
		{"trailing single byte", append(bytes.Clone(hello), 0x00), ErrTruncated},
		{"unknown TLV type", append(bytes.Clone(hello), 0x09, 0x00), ErrUnknownTLVType},
		{"TLV type zero", append(bytes.Clone(hello), 0x00, 0x00), ErrUnknownTLVType},
		{"TLV length overruns packet", append(bytes.Clone(hello), byte(TLVTextAuth), 40), ErrTLVLength},
		{"group state TLV too short", append(bytes.Clone(hello), byte(TLVGroupState), 3, 2, 0, 4), ErrTLVLength},
		{"text auth TLV too short", append(bytes.Clone(hello), byte(TLVTextAuth), 7, 1, 2, 3, 4, 5, 6, 7), ErrTLVLength},
		{"md5 auth TLV too short", append(append(bytes.Clone(hello), byte(TLVMD5Auth), 17), make([]byte, 17)...), ErrTLVLength},
		{"group state TLV bad version", append(bytes.Clone(hello), byte(TLVGroupState), 4, 1, 0, 4, 16), ErrInvalidVersion},
		{"group state TLV bad opcode", append(bytes.Clone(hello), byte(TLVGroupState), 4, 2, 9, 4, 16), ErrInvalidOpcode},
		{"group state TLV bad state", append(bytes.Clone(hello), byte(TLVGroupState), 4, 2, 0, 4, 7), ErrInvalidState},
		{"group state TLV bad ip version", append(bytes.Clone(hello), byte(TLVGroupState), 4, 2, 0, 5, 16), ErrInvalidIPVersion},
		{"ipv6 truncated virtual IP", v6[:headerLen+8], ErrTruncated},
		{"ipv6 header only", v6[:headerLen], ErrTruncated},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := Decode(tc.pkt); !errors.Is(err, tc.want) {
				t.Fatalf("Decode: got %v, want error matching %v", err, tc.want)
			}
		})
	}
}

func TestMarshalRejectsInvalid(t *testing.T) {
	cases := []struct {
		name string
		mod  func(f *Frame)
		want error
	}{
		{"bad version", func(f *Frame) { f.Version = 1 }, ErrInvalidVersion},
		{"bad opcode", func(f *Frame) { f.Opcode = 7 }, ErrInvalidOpcode},
		{"bad state", func(f *Frame) { f.State = 5 }, ErrInvalidState},
		{"bad ip version", func(f *Frame) { f.IPVersion = 3 }, ErrInvalidIPVersion},
		{"group out of range", func(f *Frame) { f.Group = 4096 }, ErrGroupRange},
		{"virtual IP family mismatch", func(f *Frame) { f.VirtualIP = netip.MustParseAddr("fd00::1") }, ErrVirtualIP},
		{"virtual IP unset", func(f *Frame) { f.VirtualIP = netip.Addr{} }, ErrVirtualIP},
		{"unknown TLV type", func(f *Frame) { f.TLVs = []TLV{{Type: 99, Value: TextAuth{}}} }, ErrUnknownTLVType},
		{"TLV value type mismatch", func(f *Frame) { f.TLVs = []TLV{{Type: TLVTextAuth, Value: GroupState{}}} }, ErrTLVLength},
		{"TLV nil value", func(f *Frame) { f.TLVs = []TLV{{Type: TLVTextAuth}} }, ErrTLVLength},
		{"group state TLV bad field", func(f *Frame) {
			f.TLVs = []TLV{{Type: TLVGroupState, Value: GroupState{Version: 1}}}
		}, ErrInvalidVersion},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			f := helloFrame()
			tc.mod(f)
			if _, err := Marshal(f); !errors.Is(err, tc.want) {
				t.Fatalf("Marshal: got %v, want error matching %v", err, tc.want)
			}
			if _, err := AppendStream(nil, f); !errors.Is(err, tc.want) {
				t.Fatalf("AppendStream: got %v, want error matching %v", err, tc.want)
			}
		})
	}
}

func FuzzDecode(f *testing.F) {
	hello, err := Marshal(helloFrame())
	if err != nil {
		f.Fatal(err)
	}
	v6, err := Marshal(fullFrameV6())
	if err != nil {
		f.Fatal(err)
	}
	f.Add(hello)
	f.Add(v6)
	f.Add(hello[:10])
	f.Add(append(bytes.Clone(hello), 1, 4, 2, 0, 4, 16))
	f.Fuzz(func(t *testing.T, data []byte) {
		frame, err := Decode(data)
		if err != nil {
			return
		}
		// Anything accepted must re-encode and re-decode identically.
		pkt, err := frame.MarshalBinary()
		if err != nil {
			t.Fatalf("decoded frame fails to re-encode: %v", err)
		}
		if !bytes.Equal(pkt, data) {
			t.Fatalf("re-encode differs:\n got %x\nwant %x", pkt, data)
		}
		if _, err := Decode(pkt); err != nil {
			t.Fatalf("re-decode of re-encoded frame failed: %v", err)
		}
	})
}
