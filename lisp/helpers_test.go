package lisp

import (
	"net"
	"reflect"
	"testing"
)

func ip4(a, b, c, d byte) net.IP {
	return net.IPv4(a, b, c, d)
}

func sampleMapRequest(irc int) *MapRequest {
	rlocs := make([]net.IP, irc)
	for i := range rlocs {
		rlocs[i] = ip4(10, 0, 0, byte(i+1))
	}
	eids := make([]net.IP, irc+1)
	for i := range eids {
		eids[i] = ip4(192, 168, byte(i), 1)
	}
	return &MapRequest{
		Authoritative: true,
		Probe:         true,
		Nonce:         0x1122334455667788,
		SourceEIDAFI:  AFIIPv4,
		SourceEID:     ip4(172, 16, 0, 1),
		ITRRLOCAFI:    AFIIPv4,
		ITRRLOCs:      rlocs,
		EIDAFI:        AFIIPv4,
		EIDs:          eids,
	}
}

func sampleRecord(locators int, v6 bool) MapRecord {
	rec := MapRecord{
		TTL:            1440,
		LocatorCount:   uint8(locators),
		MaskLen:        24,
		Action:         0,
		Authoritative:  true,
		VersionPresent: true,
		MapVersion:     0x0102,
		EIDAFI:         AFIIPv4,
		EID:            ip4(192, 0, 2, 0),
	}
	for i := 0; i < locators; i++ {
		afi := AFIIPv4
		addr := ip4(203, 0, 113, byte(i+1)).To4()
		if v6 {
			afi = AFIIPv6
			addr = net.ParseIP("2001:db8::1").To16()
			rec.EIDAFI = AFIIPv6
			rec.EID = net.ParseIP("2001:db8:1::")
			rec.MaskLen = 64
		}
		rec.Locators = append(rec.Locators, Locator{
			R:               true,
			Priority:        1,
			Weight:          100,
			MulticastPrio:   255,
			MulticastWeight: 0,
			Nonce:           uint32(0x900 + i),
			AFI:             afi,
			Addr:            addr,
		})
	}
	return rec
}

func sampleReply() *MapReply {
	return &MapReply{
		Probe:   true,
		Nonce:   0xdeadbeefcafe,
		Records: []MapRecord{sampleRecord(2, false)},
	}
}

func sampleRegister() *MapRegister {
	return &MapRegister{
		ProxyMapReply: true,
		WantNotify:    true,
		Nonce:         0xabcdef0123456789,
		KeyID:         1,
		AuthData:      []byte{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16},
		XTRID:         uint128{Hi: 0x1111, Lo: 0x2222},
		SiteID:        0x3333,
		Records:       []MapRecord{sampleRecord(1, false)},
	}
}

func sampleNotify(xtr bool) *MapNotify {
	n := &MapNotify{
		XTRPresent: xtr,
		Nonce:      0xabcdef0123456789,
		KeyID:      1,
		AuthData:   []byte{0xde, 0xad},
		Records:    []MapRecord{sampleRecord(0, false)},
	}
	if xtr {
		n.XTRID = uint128{Hi: 9, Lo: 8}
		n.SiteID = 7
	}
	return n
}

func sampleECM(inner Message, v6 bool) *EncapsulatedControl {
	e := &EncapsulatedControl{
		SrcPort: 12345,
		DstPort: 4342,
		Inner:   inner,
	}
	if v6 {
		e.SrcIP = net.ParseIP("2001:db8::1")
		e.DstIP = net.ParseIP("2001:db8::2")
	} else {
		e.SrcIP = ip4(198, 51, 100, 1)
		e.DstIP = ip4(198, 51, 100, 2)
	}
	return e
}

// canonicalIP forces IPv4 values into their 4-byte wire form so decoded
// messages compare equal to hand-built ones.
func canonicalIP(ip net.IP) net.IP {
	if ip == nil {
		return nil
	}
	if v4 := ip.To4(); v4 != nil {
		return v4
	}
	return ip
}

func canonicalReply(r *MapReply) *MapReply {
	out := *r
	out.Records = append([]MapRecord(nil), r.Records...)
	for i := range out.Records {
		out.Records[i].EID = canonicalIP(out.Records[i].EID)
		locs := append([]Locator(nil), out.Records[i].Locators...)
		for j := range locs {
			locs[j].Addr = canonicalIP(locs[j].Addr)
		}
		out.Records[i].Locators = locs
	}
	return &out
}

func canonicalRegister(r *MapRegister) *MapRegister {
	out := *r
	cp := canonicalReply(&MapReply{Records: r.Records})
	out.Records = cp.Records
	return &out
}

func canonicalNotify(n *MapNotify) *MapNotify {
	out := *n
	cp := canonicalReply(&MapReply{Records: n.Records})
	out.Records = cp.Records
	return &out
}

func deepEqualIP(t *testing.T, name string, want, got any) {
	t.Helper()
	if !reflect.DeepEqual(want, got) {
		t.Fatalf("%s mismatch:\nwant=%#v\ngot =%#v", name, want, got)
	}
}
