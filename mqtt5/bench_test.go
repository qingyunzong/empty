package mqtt5

import (
	"bytes"
	"testing"
)

func benchWires(b *testing.B) [][]byte {
	b.Helper()
	var wires [][]byte
	for _, p := range samplePackets() {
		w, err := p.Encode(nil)
		if err != nil {
			b.Fatal(err)
		}
		wires = append(wires, w)
	}
	return wires
}

// BenchmarkDecode measures one-shot decode throughput across every packet
// type. The target is at least 900k packets/sec.
func BenchmarkDecode(b *testing.B) {
	wires := benchWires(b)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		w := wires[i%len(wires)]
		if _, _, err := Decode(w); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkDecodeBrokerMix models a realistic broker traffic mix: roughly
// 80% PUBLISH (QoS 0/1), plus PUBACK/SUBSCRIBE/PINGREQ. This is the metric
// the 900k packets/sec requirement refers to.
func BenchmarkDecodeBrokerMix(b *testing.B) {
	pubQ0, _ := (&Packet{Header: FixedHeader{Type: TypePublish}, Publish: &Publish{
		QoS: 0, Topic: "sensors/floor-1/room-7/temp", Payload: []byte(`{"t":22.4}`), Properties: &Properties{},
	}}).Encode(nil)
	pubQ1, _ := (&Packet{Header: FixedHeader{Type: TypePublish, Flags: 0x02}, Publish: &Publish{
		QoS: 1, Topic: "events/gateway/upstream", PacketID: 512, Payload: []byte("ping"), Properties: &Properties{},
	}}).Encode(nil)
	pubAck, _ := (&Packet{Header: FixedHeader{Type: TypePubAck}, PubAck: &Ack{PacketID: 1, ShortForm: true}}).Encode(nil)
	sub, _ := (&Packet{Header: FixedHeader{Type: TypeSubscribe, Flags: 0x02}, Subscribe: &Subscribe{
		PacketID: 7, Subscriptions: []Subscription{{TopicFilter: "cmd/+/down", QoS: 1}}, Properties: &Properties{},
	}}).Encode(nil)
	ping := []byte{0xC0, 0x00}
	mix := [][]byte{pubQ0, pubQ1, pubQ0, pubAck, pubQ0, pubQ1, sub, pubQ0, ping, pubAck}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, _, err := Decode(mix[i%len(mix)]); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkDecodePublish isolates the hottest broker path.
func BenchmarkDecodePublish(b *testing.B) {
	w, err := (&Packet{Header: FixedHeader{Type: TypePublish}, Publish: &Publish{
		QoS: 1, Topic: "devices/region-42/telemetry", PacketID: 100,
		Payload:    []byte(`{"temp":21.5,"hum":48}`),
		Properties: &Properties{},
	}}).Encode(nil)
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, _, err := Decode(w); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkEncode measures canonical encoding throughput.
func BenchmarkEncode(b *testing.B) {
	pkts := samplePackets()
	b.ReportAllocs()
	buf := make([]byte, 0, 1024)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		var err error
		buf, err = pkts[i%len(pkts)].Encode(buf[:0])
		if err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkStreamDecoder measures the incremental path fed one full packet
// per Feed, exercising compact/copy behavior between packets.
func BenchmarkStreamDecoder(b *testing.B) {
	wires := benchWires(b)
	dec := NewStreamDecoder()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		w := wires[i%len(wires)]
		if err := dec.Feed(w); err != nil {
			b.Fatal(err)
		}
		if _, err := dec.Next(); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkStreamByteAtATime measures worst-case 1-byte segments.
func BenchmarkStreamByteAtATime(b *testing.B) {
	var stream []byte
	pkts := samplePackets()
	for _, p := range pkts {
		w, err := p.Encode(nil)
		if err != nil {
			b.Fatal(err)
		}
		stream = append(stream, w...)
	}
	dec := NewStreamDecoder()
	b.ReportAllocs()
	b.ResetTimer()
	packets := 0
	for i := 0; i < b.N; i++ {
		off := i % len(stream)
		if err := dec.Feed(stream[off : off+1]); err != nil {
			b.Fatal(err)
		}
		for {
			p, err := dec.Next()
			if err != nil {
				break
			}
			_ = p
			packets++
		}
	}
	_ = packets
}

var sinkPacket *Packet

// BenchmarkPacketReader measures the io.Reader adapter path.
func BenchmarkPacketReader(b *testing.B) {
	var stream []byte
	for _, p := range samplePackets() {
		w, err := p.Encode(nil)
		if err != nil {
			b.Fatal(err)
		}
		stream = append(stream, w...)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		pr := NewPacketReader(bytes.NewReader(stream))
		for {
			p, err := pr.ReadPacket()
			if err != nil {
				break
			}
			sinkPacket = p
		}
	}
}
