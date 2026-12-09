package lspping

import (
	"net/netip"
	"testing"
)

// benchFrame is a realistic probe frame: echo request with a 2-entry FEC
// stack, matching the sizing of a typical core-network LSP ping probe.
func benchFrame(b *testing.B) []byte {
	b.Helper()
	msg := &Message{
		Header: Header{
			MessageType:    MessageTypeEchoRequest,
			ReplyMode:      ReplyModeUDP,
			SenderHandle:   1,
			SequenceNumber: 7,
		},
		FECStack: []FEC{
			{Type: FECTypeLDPv4Prefix, Prefix: netip.MustParsePrefix("10.0.0.0/8")},
			{Type: FECTypeRSVPv4LSP,
				TunnelEndpoint:   netip.MustParseAddr("203.0.113.1"),
				TunnelID:         7,
				ExtendedTunnelID: netip.MustParseAddr("203.0.113.1"),
				SenderAddress:    netip.MustParseAddr("198.51.100.2"),
				LSPID:            9},
		},
	}
	raw, err := msg.Marshal()
	if err != nil {
		b.Fatalf("Marshal: %v", err)
	}
	return raw
}

func BenchmarkDecode(b *testing.B) {
	raw := benchFrame(b)
	b.SetBytes(int64(len(raw)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		m, err := Decode(raw)
		if err != nil {
			b.Fatalf("Decode: %v", err)
		}
		if len(m.FECStack) != 2 {
			b.Fatalf("FEC count %d", len(m.FECStack))
		}
	}
}

func BenchmarkDecodeParallel(b *testing.B) {
	raw := benchFrame(b)
	b.ReportAllocs()
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		for pb.Next() {
			if _, err := Decode(raw); err != nil {
				b.Fatalf("Decode: %v", err)
			}
		}
	})
}

func BenchmarkMarshal(b *testing.B) {
	raw := benchFrame(b)
	m, err := Decode(raw)
	if err != nil {
		b.Fatalf("Decode: %v", err)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := m.Marshal(); err != nil {
			b.Fatalf("Marshal: %v", err)
		}
	}
}
