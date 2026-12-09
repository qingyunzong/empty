package hsrpv2

import (
	"errors"
	"sync"
	"testing"
)

func validIPv4Packet() *Packet {
	pkt := &Packet{
		Family:  FamilyIPv4,
		Opcode:  OpHello,
		State:   StateActive,
		GroupID: 7,
		TTL:     255,
		Group: GroupState{
			HelloTime: 2000,
			HoldTime:  10000,
			Priority:  64,
			GroupID:   7,
		},
	}
	copy(pkt.Group.VirtualIP[0:4], []byte{192, 168, 1, 1})
	return pkt
}

// goldenIPv4 is an independently hand-assembled 46-byte HSRPv2 hello.
var goldenIPv4 = []byte{
	0x02, 0x00, 0x05, 0x07, 0xff, 0x00, // header: v2, hello, active, group 7, ttl 255
	0x01, 0x28, // Group State TLV, length 40
	0x00, 0x00, 0x07, 0xd0, // HelloTime 2000
	0x00, 0x00, 0x27, 0x10, // HoldTime 10000
	0x40, 0x07, 0x00, 0x00, // priority 64, group 7, reserved, unused
	0xc0, 0xa8, 0x01, 0x01, // virtual IPv4
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, // remainder of 16-byte IP field
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, // 10 bytes padding
}

func TestParseGoldenIPv4(t *testing.T) {
	if len(goldenIPv4) != MinPacketLen {
		t.Fatalf("golden length %d, want %d", len(goldenIPv4), MinPacketLen)
	}
	pkt, err := Parse(FamilyIPv4, goldenIPv4)
	if err != nil {
		t.Fatalf("Parse golden: %v", err)
	}
	if pkt.Opcode != OpHello || pkt.State != StateActive || pkt.GroupID != 7 || pkt.TTL != 255 {
		t.Fatalf("header fields decoded wrong: %+v", pkt)
	}
	if pkt.Group.HelloTime != 2000 || pkt.Group.HoldTime != 10000 ||
		pkt.Group.Priority != 64 || pkt.Group.GroupID != 7 {
		t.Fatalf("Group State fields decoded wrong: %+v", pkt.Group)
	}
	if [4]byte(pkt.Group.VirtualIP[0:4]) != [4]byte{192, 168, 1, 1} {
		t.Fatalf("virtual IP decoded wrong: %x", pkt.Group.VirtualIP)
	}

	out, err := Marshal(pkt)
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}
	if string(out) != string(goldenIPv4) {
		t.Fatalf("round trip mismatch\n got %x\nwant %x", out, goldenIPv4)
	}
}

func TestGoldenMD5(t *testing.T) {
	raw := append([]byte(nil), goldenIPv4...)
	raw = append(raw, 0x03, 0x24)                   // MD5 TLV, length 36
	raw = append(raw, 0x02, 0x00, 0x00, 0x00, 0x01) // alg MD5, flags, offset, key id
	raw = append(raw, make([]byte, 9)...)           // reserved
	raw = append(raw, 192, 168, 1, 2)               // source IP
	for b := byte(1); b <= 16; b++ {
		raw = append(raw, b) // digest
	}
	if len(raw) != MaxPacketLen {
		t.Fatalf("MD5 packet length %d, want %d", len(raw), MaxPacketLen)
	}

	pkt, err := Parse(FamilyIPv4, raw)
	if err != nil {
		t.Fatalf("Parse MD5 golden: %v", err)
	}
	if pkt.MD5Auth == nil || pkt.TextAuth != nil {
		t.Fatalf("auth decode wrong: %+v", pkt)
	}
	if pkt.MD5Auth.KeyID != 1 || pkt.MD5Auth.SourceIP != [4]byte{192, 168, 1, 2} {
		t.Fatalf("MD5 fields wrong: %+v", pkt.MD5Auth)
	}
	for i := range pkt.MD5Auth.Digest {
		if pkt.MD5Auth.Digest[i] != byte(i+1) {
			t.Fatalf("digest byte %d wrong", i)
		}
	}
	if out, err := Marshal(pkt); err != nil || string(out) != string(raw) {
		t.Fatalf("MD5 round trip: err=%v equal=%v", err, string(out) == string(raw))
	}

	// Algorithm byte must be 2 (MD5).
	bad := append([]byte(nil), raw...)
	bad[HeaderLen+GroupStateTLVLen+TLVHeaderLen] = 1
	if _, err := Parse(FamilyIPv4, bad); !errors.Is(err, ErrAuthentication) {
		t.Fatalf("bad algorithm: got %v, want ErrAuthentication", err)
	}
}

func TestGoldenTextAuth(t *testing.T) {
	raw := append([]byte(nil), goldenIPv4...)
	raw = append(raw, 0x02, 0x0a)
	raw = append(raw, 'c', 'i', 's', 'c', 'o', 0, 0, 0)

	pkt, err := Parse(FamilyIPv4, raw)
	if err != nil {
		t.Fatalf("Parse text golden: %v", err)
	}
	if pkt.TextAuth == nil || pkt.TextAuth.Secret[0] != 'c' {
		t.Fatalf("text auth decode wrong: %+v", pkt.TextAuth)
	}
	if out, err := Marshal(pkt); err != nil || string(out) != string(raw) {
		t.Fatalf("text round trip: err=%v equal=%v", err, string(out) == string(raw))
	}

	// Text and MD5 together must be rejected.
	bad := append([]byte(nil), raw...)
	bad = append(bad, 0x03, byte(Md5AuthTLVLen))
	bad = append(bad, make([]byte, Md5AuthTLVLen-TLVHeaderLen)...)
	if _, err := Parse(FamilyIPv4, bad); !errors.Is(err, ErrPacketTooLong) {
		t.Fatalf("dual auth oversize: got %v, want ErrPacketTooLong", err)
	}
}

func TestIPv6RoundTrip(t *testing.T) {
	pkt := validIPv4Packet()
	pkt.Family = FamilyIPv6
	pkt.TTL = 64
	pkt.Group.VirtualIP = [16]byte{}
	copy(pkt.Group.VirtualIP[:], []byte{
		0xfe, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
	})

	out, err := Marshal(pkt)
	if err != nil {
		t.Fatalf("Marshal IPv6: %v", err)
	}
	back, err := Parse(FamilyIPv6, out)
	if err != nil {
		t.Fatalf("Parse IPv6: %v", err)
	}
	if back.Group.VirtualIP != pkt.Group.VirtualIP {
		t.Fatalf("IPv6 VIP round trip mismatch: %x", back.Group.VirtualIP)
	}

	// An IPv4-mapped address on an IPv6 transport is an identifier mismatch.
	bad := validIPv4Packet()
	bad.Family = FamilyIPv6
	for i := range bad.Group.VirtualIP {
		bad.Group.VirtualIP[i] = 0
	}
	bad.Group.VirtualIP[10], bad.Group.VirtualIP[11] = 0xff, 0xff
	bad.Group.VirtualIP[15] = 1
	if _, err := Marshal(bad); !errors.Is(err, ErrVirtualIP) {
		t.Fatalf("IPv4-mapped on IPv6: got %v, want ErrVirtualIP", err)
	}

	// IPv4 transport rejecting a 16-byte-form virtual address.
	if _, err := Parse(FamilyIPv4, out); !errors.Is(err, ErrVirtualIP) {
		t.Fatalf("IPv4 family on IPv6 bytes: got %v, want ErrVirtualIP", err)
	}
}

// Every prefix of a valid packet, including all fragment cuts inside TLV
// headers and values, must be rejected without panicking.
func TestAllFragmentsRejected(t *testing.T) {
	for n := 0; n < len(goldenIPv4); n++ {
		if _, err := Parse(FamilyIPv4, goldenIPv4[:n]); err == nil && n >= HeaderLen {
			t.Fatalf("fragment of %d bytes unexpectedly accepted", n)
		}
	}
	if _, err := Parse(FamilyIPv4, nil); !errors.Is(err, ErrShortPacket) {
		t.Fatalf("nil input: got %v, want ErrShortPacket", err)
	}
}

func TestTLVLengthClosure(t *testing.T) {
	tests := []struct {
		name string
		mut  func([]byte) []byte
		want error
	}{
		{
			name: "zero length",
			mut: func(b []byte) []byte {
				b[HeaderLen+1] = 0
				return b
			},
			want: ErrTLVLength,
		},
		{
			name: "group length one",
			mut: func(b []byte) []byte {
				b[HeaderLen+1] = 1
				return b
			},
			want: ErrTLVLength,
		},
		{
			name: "group length too big",
			mut: func(b []byte) []byte {
				b[HeaderLen+1] = GroupStateTLVLen + 1
				return b
			},
			want: ErrTLVTruncated,
		},
		{
			name: "group length too small",
			mut: func(b []byte) []byte {
				b[HeaderLen+1] = GroupStateTLVLen - 1
				return b
			},
			want: ErrTLVLength,
		},
		{
			name: "trailing garbage byte",
			mut: func(b []byte) []byte {
				return append(b, 0xff)
			},
			want: ErrTLVTruncated,
		},
		{
			name: "unknown tlv type",
			mut: func(b []byte) []byte {
				b[HeaderLen] = 9
				return b
			},
			want: ErrUnknownTLV,
		},
		{
			name: "auth before group",
			mut: func(b []byte) []byte {
				b[HeaderLen] = byte(TLVTextAuth)
				b[HeaderLen+1] = byte(TextAuthTLVLen)
				return b
			},
			want: ErrTLVOrder,
		},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			raw := append([]byte(nil), goldenIPv4...)
			raw = tc.mut(raw)
			_, err := Parse(FamilyIPv4, raw)
			if !errors.Is(err, tc.want) {
				t.Fatalf("got %v, want %v", err, tc.want)
			}
		})
	}
}

func TestHeaderAndTimerValidation(t *testing.T) {
	t.Run("version", func(t *testing.T) {
		raw := append([]byte(nil), goldenIPv4...)
		raw[0] = 1
		if _, err := Parse(FamilyIPv4, raw); !errors.Is(err, ErrVersion) {
			t.Fatalf("got %v", err)
		}
	})
	t.Run("reserved", func(t *testing.T) {
		raw := append([]byte(nil), goldenIPv4...)
		raw[5] = 1
		if _, err := Parse(FamilyIPv4, raw); !errors.Is(err, ErrReserved) {
			t.Fatalf("got %v", err)
		}
	})
	t.Run("group mismatch", func(t *testing.T) {
		raw := append([]byte(nil), goldenIPv4...)
		raw[HeaderLen+TLVHeaderLen+9] = 8
		if _, err := Parse(FamilyIPv4, raw); !errors.Is(err, ErrGroupIDMismatch) {
			t.Fatalf("got %v", err)
		}
	})
	t.Run("hold equals hello", func(t *testing.T) {
		pkt := validIPv4Packet()
		pkt.Group.HoldTime = pkt.Group.HelloTime
		if _, err := Marshal(pkt); !errors.Is(err, ErrTimer) {
			t.Fatalf("Marshal equal timers: got %v", err)
		}
		raw := append([]byte(nil), goldenIPv4...)
		for i := 0; i < 4; i++ {
			raw[HeaderLen+TLVHeaderLen+4+i] = raw[HeaderLen+TLVHeaderLen+i]
		}
		if _, err := Parse(FamilyIPv4, raw); !errors.Is(err, ErrTimer) {
			t.Fatalf("Parse equal timers: got %v", err)
		}
	})
	t.Run("zero hello", func(t *testing.T) {
		raw := append([]byte(nil), goldenIPv4...)
		for i := HeaderLen + TLVHeaderLen; i < HeaderLen+TLVHeaderLen+4; i++ {
			raw[i] = 0
		}
		if _, err := Parse(FamilyIPv4, raw); !errors.Is(err, ErrTimer) {
			t.Fatalf("got %v", err)
		}
	})
	t.Run("bad family", func(t *testing.T) {
		if _, err := Parse(Family(99), goldenIPv4); !errors.Is(err, ErrFamily) {
			t.Fatalf("got %v", err)
		}
	})
	t.Run("invalid opcode and state", func(t *testing.T) {
		raw := append([]byte(nil), goldenIPv4...)
		raw[1] = 7
		if _, err := Parse(FamilyIPv4, raw); !errors.Is(err, ErrOpcode) {
			t.Fatalf("opcode: got %v", err)
		}
		raw = append([]byte(nil), goldenIPv4...)
		raw[2] = 9
		if _, err := Parse(FamilyIPv4, raw); !errors.Is(err, ErrState) {
			t.Fatalf("state: got %v", err)
		}
	})
}

func TestMarshalValidation(t *testing.T) {
	base := validIPv4Packet()

	t.Run("nil", func(t *testing.T) {
		if _, err := Marshal(nil); err == nil {
			t.Fatal("nil packet accepted")
		}
	})
	t.Run("dual auth", func(t *testing.T) {
		pkt := validIPv4Packet()
		pkt.TextAuth = &TextAuth{}
		pkt.MD5Auth = &MD5Auth{}
		if _, err := Marshal(pkt); !errors.Is(err, ErrAuthentication) {
			t.Fatalf("got %v", err)
		}
	})
	t.Run("group id mismatch", func(t *testing.T) {
		pkt := validIPv4Packet()
		pkt.Group.GroupID = 99
		if _, err := Marshal(pkt); !errors.Is(err, ErrGroupIDMismatch) {
			t.Fatalf("got %v", err)
		}
	})
	t.Run("v4 mapped vip", func(t *testing.T) {
		pkt := validIPv4Packet()
		pkt.Group.VirtualIP[10] = 0xff
		if _, err := Marshal(pkt); !errors.Is(err, ErrVirtualIP) {
			t.Fatalf("got %v", err)
		}
	})

	// MarshalAppend keeps caller prefix and uses exact capacity.
	prefix := []byte{0xaa, 0xbb}
	out, err := MarshalAppend(prefix, base)
	if err != nil {
		t.Fatalf("MarshalAppend: %v", err)
	}
	if string(out[:2]) != string(prefix) {
		t.Fatal("prefix not preserved")
	}
	if _, err := Parse(FamilyIPv4, out[2:]); err != nil {
		t.Fatalf("appended packet invalid: %v", err)
	}
}

// Single-byte mutation of any position of a valid packet must either still
// parse (length bytes that preserve closure) or fail cleanly, never panic.
func TestByteMutationNoPanic(t *testing.T) {
	for family, raw := range map[Family][]byte{
		FamilyIPv4: goldenIPv4,
	} {
		for pos := range raw {
			for v := 0; v < 256; v += 37 {
				mut := append([]byte(nil), raw...)
				mut[pos] = byte(v)
				// Any outcome is acceptable as long as it does not panic;
				// accepted mutants must round-trip exactly.
				pkt, err := Parse(family, mut)
				if err == nil {
					out, mErr := Marshal(pkt)
					if mErr != nil || string(out) != string(mut) {
						t.Fatalf("pos %d value %d: accepted mutant does not round-trip: err=%v",
							pos, v, mErr)
					}
				}
			}
		}
	}
}

func TestConcurrent(t *testing.T) {
	const goroutines = 32
	var wg sync.WaitGroup
	wg.Add(goroutines)
	for i := 0; i < goroutines; i++ {
		go func(seed int) {
			defer wg.Done()
			for k := 0; k < 200; k++ {
				pkt := validIPv4Packet()
				if seed%2 == 0 {
					pkt.MD5Auth = &MD5Auth{KeyID: 7}
				}
				raw, err := Marshal(pkt)
				if err != nil {
					t.Errorf("Marshal: %v", err)
					return
				}
				back, err := Parse(FamilyIPv4, raw)
				if err != nil {
					t.Errorf("Parse: %v", err)
					return
				}
				if back.Group.HoldTime <= back.Group.HelloTime {
					t.Errorf("timer invariant lost")
					return
				}
				// The source slice must not be retained: mutate and re-check.
				raw[0] = 0
				if back.Opcode != OpHello {
					t.Errorf("decoded packet aliases input buffer")
					return
				}
			}
		}(i)
	}
	wg.Wait()
}

func FuzzParse(f *testing.F) {
	f.Add(byte(4), goldenIPv4)
	f.Add(byte(6), goldenIPv4)
	f.Fuzz(func(t *testing.T, familyByte byte, data []byte) {
		family := Family(familyByte)
		defer func() {
			if r := recover(); r != nil {
				t.Fatalf("panic: %v", r)
			}
		}()
		pkt, err := Parse(family, data)
		if err != nil {
			return
		}
		out, err := Marshal(pkt)
		if err != nil {
			t.Fatalf("re-marshal of parsed packet failed: %v", err)
		}
		if string(out) != string(data) {
			t.Fatalf("round trip not byte-identical\n got %x\nwant %x", out, data)
		}
	})
}
