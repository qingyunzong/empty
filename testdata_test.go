package ospfv3

import (
	"encoding/binary"
	"testing"
)

func prefixFixture(plen uint8, options uint8, bytes ...byte) Prefix {
	var p Prefix
	p.PrefixLength = plen
	p.PrefixOptions = options
	copy(p.Address[:], bytes)
	return p
}

func routerLSATest(t testing.TB) *LSA {
	t.Helper()
	return &LSA{
		Header: LSAHeader{
			Age:               10,
			Type:              LSATypeRouter,
			LinkStateID:       1,
			AdvertisingRouter: 0x01010101,
			SequenceNumber:    0x80000001,
		},
		Router: &RouterLSA{
			Flags: RouterFlagB | RouterFlagE,
			Links: []RouterLink{
				{
					Type:                RouterLinkPointToPoint,
					Metric:              10,
					InterfaceID:         7,
					NeighborInterfaceID: 8,
					NeighborRouterID:    0x02020202,
				},
				{
					Type:                RouterLinkTransitNetwork,
					Metric:              20,
					InterfaceID:         9,
					NeighborInterfaceID: 10,
					NeighborRouterID:    0x03030303,
				},
			},
		},
	}
}

func networkLSATest(t testing.TB) *LSA {
	t.Helper()
	var ll [16]byte
	ll[0], ll[1] = 0xfe, 0x80
	ll[15] = 0x01
	return &LSA{
		Header: LSAHeader{
			Age:               11,
			Type:              LSATypeNetwork,
			LinkStateID:       2,
			AdvertisingRouter: 0x01010101,
			SequenceNumber:    0x80000002,
		},
		Network: &NetworkLSA{
			LinkLocalAddress: ll,
			Neighbors:        []uint32{0x01010101, 0x02020202, 0x03030303},
		},
	}
}

func interAreaRouterLSATest(t testing.TB) *LSA {
	t.Helper()
	return &LSA{
		Header: LSAHeader{
			Age:               12,
			Type:              LSATypeInterAreaRouter,
			LinkStateID:       3,
			AdvertisingRouter: 0x01010101,
			SequenceNumber:    0x80000003,
		},
		InterAreaRouter: &InterAreaRouterLSA{DestinationRouterID: 0x04040404},
	}
}

func interAreaPrefixLSATest(t testing.TB) *LSA {
	t.Helper()
	return &LSA{
		Header: LSAHeader{
			Age:               13,
			Type:              LSATypeInterAreaPrefix,
			LinkStateID:       4,
			AdvertisingRouter: 0x01010101,
			SequenceNumber:    0x80000004,
		},
		Prefix: &PrefixLSA{Prefixes: []Prefix{
			prefixFixture(64, 0x08, 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1),
		}},
	}
}

func asExternalLSATest(t testing.TB) *LSA {
	t.Helper()
	var fwd [16]byte
	fwd[0], fwd[1] = 0xfe, 0x80
	fwd[15] = 0x02
	return &LSA{
		Header: LSAHeader{
			Age:               14,
			Type:              LSATypeASExternal,
			LinkStateID:       5,
			AdvertisingRouter: 0x01010101,
			SequenceNumber:    0x80000005,
		},
		ASExternal: &ASExternalLSA{
			Flags:             ExternalFlagE,
			Metric:            0x00ffff,
			Prefix:            prefixFixture(24, 0, 0x20, 0x01, 0x0d),
			ReferencedLSAType: 0,
			ForwardingAddress: fwd,
			ExternalRouteTag:  0x12345678,
		},
	}
}

func nssaExternalLSATest(t testing.TB) *LSA {
	t.Helper()
	l := asExternalLSATest(t)
	l.Header.Type = LSATypeNSSAExternal
	l.Header.LinkStateID = 6
	l.Header.SequenceNumber = 0x80000006
	l.ASExternal = nil
	l.NSSAExternal = &ASExternalLSA{
		Flags:            ExternalFlagT,
		Metric:           0x000010,
		Prefix:           prefixFixture(48, 0, 0x20, 0x01, 0x0d, 0xb8, 1, 0),
		ExternalRouteTag: 0x87654321,
	}
	return l
}

func linkLocalLSATest(t testing.TB) *LSA {
	t.Helper()
	var ll [16]byte
	ll[0], ll[1] = 0xfe, 0x80
	ll[15] = 0x03
	return &LSA{
		Header: LSAHeader{
			Age:               15,
			Type:              LSATypeLinkLocal,
			LinkStateID:       7,
			AdvertisingRouter: 0x01010101,
			SequenceNumber:    0x80000007,
		},
		LinkLocal: &LinkLocalLSA{LinkLocalAddress: ll},
	}
}

func intraAreaPrefixLSATest(t testing.TB) *LSA {
	t.Helper()
	return &LSA{
		Header: LSAHeader{
			Age:               16,
			Type:              LSATypeIntraAreaPrefix,
			LinkStateID:       8,
			AdvertisingRouter: 0x01010101,
			SequenceNumber:    0x80000008,
		},
		Prefix: &PrefixLSA{Prefixes: []Prefix{
			prefixFixture(20, 0x08, 0x20, 0x01, 0x10),
			prefixFixture(0, 0),
			prefixFixture(128, 0x08,
				0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1,
				0, 0, 0, 2, 0, 0, 0, 3),
		}},
	}
}

func unknownLSATest(t testing.TB) *LSA {
	t.Helper()
	return &LSA{
		Header: LSAHeader{
			Age:               17,
			Type:              LSAType(0xa0ff),
			LinkStateID:       9,
			AdvertisingRouter: 0x01010101,
			SequenceNumber:    0x80000009,
		},
		Unknown: &UnknownLSA{Payload: []byte{0xde, 0xad, 0xbe, 0xef, 0x01}},
	}
}

func allLSAFixtures(t testing.TB) []*LSA {
	t.Helper()
	return []*LSA{
		routerLSATest(t),
		networkLSATest(t),
		interAreaRouterLSATest(t),
		interAreaPrefixLSATest(t),
		asExternalLSATest(t),
		nssaExternalLSATest(t),
		linkLocalLSATest(t),
		intraAreaPrefixLSATest(t),
		unknownLSATest(t),
	}
}

func mustMarshalLSA(t testing.TB, l *LSA) []byte {
	t.Helper()
	b, err := l.Marshal()
	if err != nil {
		t.Fatalf("marshal LSA %s: %v", l.Header.Type, err)
	}
	if err := ValidateLSA(b); err != nil {
		t.Fatalf("generated LSA %s failed validation: %v", l.Header.Type, err)
	}
	return b
}

func sealLSA(t testing.TB, b []byte) []byte {
	t.Helper()
	if len(b) < LSAHeaderLen {
		t.Fatalf("cannot seal short LSA")
	}
	binary.BigEndian.PutUint16(b[18:20], uint16(len(b)))
	b[16], b[17] = 0, 0
	x, y := fletcherChecksum(b)
	b[16], b[17] = x, y
	return b
}

func mustMarshalPacket(t testing.TB, p *Packet) []byte {
	t.Helper()
	b, err := p.Marshal()
	if err != nil {
		t.Fatalf("marshal packet %s: %v", p.Header.Type, err)
	}
	if err := ValidatePacket(b); err != nil {
		t.Fatalf("generated packet %s failed validation: %v", p.Header.Type, err)
	}
	return b
}

func helloPacketTest() *Packet {
	return &Packet{
		Header: Header{RouterID: 0x01010101, AreaID: 1, InstanceID: 7},
		Hello: &Hello{
			InterfaceID:            42,
			RouterPriority:         1,
			Options:                0x000019,
			HelloInterval:          10,
			DeadInterval:           40,
			DesignatedRouter:       0x02020202,
			BackupDesignatedRouter: 0x03030303,
			Neighbors:              []uint32{0x04040404, 0x05050505},
		},
	}
}

func ddPacketTest(t testing.TB) *Packet {
	t.Helper()
	raw := mustMarshalLSA(t, routerLSATest(t))
	h1, _ := DecodeLSAHeader(raw)
	raw2 := mustMarshalLSA(t, networkLSATest(t))
	h2, _ := DecodeLSAHeader(raw2)
	return &Packet{
		Header: Header{RouterID: 0x01010101, AreaID: 1},
		DD: &DatabaseDescription{
			Options: 0x000019,
			Flags:   DDFlagS | DDFlagO,
			MTU:     1500,
			LSAs:    []LSAHeader{h1, h2},
		},
	}
}

func lsrPacketTest() *Packet {
	return &Packet{
		Header: Header{RouterID: 0x01010101, AreaID: 1},
		LSR: &LinkStateRequest{Requests: []LSRRequest{
			{Type: LSATypeRouter, LinkStateID: 1, AdvertisingRouter: 0x01010101},
			{Type: LSATypeNetwork, LinkStateID: 2, AdvertisingRouter: 0x02020202},
			{Type: LSAType(0xa0ff), LinkStateID: 3, AdvertisingRouter: 0x03030303},
		}},
	}
}

func lsuPacketTest(t testing.TB) *Packet {
	t.Helper()
	return &Packet{
		Header: Header{RouterID: 0x01010101, AreaID: 1},
		LSU:    &LinkStateUpdate{LSAs: allLSAFixtures(t)},
	}
}

func lsaAckPacketTest(t testing.TB) *Packet {
	t.Helper()
	raw := mustMarshalLSA(t, routerLSATest(t))
	h1, _ := DecodeLSAHeader(raw)
	raw2 := mustMarshalLSA(t, unknownLSATest(t))
	h2, _ := DecodeLSAHeader(raw2)
	return &Packet{
		Header: Header{RouterID: 0x01010101, AreaID: 1},
		LSAck:  &LinkStateAck{Headers: []LSAHeader{h1, h2}},
	}
}

func allPacketFixtures(t testing.TB) []*Packet {
	t.Helper()
	return []*Packet{
		helloPacketTest(),
		ddPacketTest(t),
		lsrPacketTest(),
		lsuPacketTest(t),
		lsaAckPacketTest(t),
	}
}
