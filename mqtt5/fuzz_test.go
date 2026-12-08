package mqtt5

import (
	"reflect"
	"testing"
)

// FuzzDecode feeds arbitrary bytes to Decode. It must never panic and must
// never report success with an inconsistent consumed length.
func FuzzDecode(f *testing.F) {
	seedWireCorpus(f)
	f.Fuzz(func(t *testing.T, b []byte) {
		defer func() {
			if r := recover(); r != nil {
				t.Fatalf("Decode panicked: %v", r)
			}
		}()
		p, n, err := Decode(b)
		if err != nil {
			if p != nil {
				t.Fatalf("error returned with non-nil packet")
			}
			if n != 0 {
				t.Fatalf("error returned with consumed=%d", n)
			}
			_ = ErrorCode(err)
			return
		}
		if n <= 0 || n > len(b) {
			t.Fatalf("consumed %d out of %d", n, len(b))
		}
		if p == nil {
			t.Fatal("nil packet with nil error")
		}
		// A successfully decoded packet must re-encode and decode again.
		wire, encErr := p.Encode(nil)
		if encErr != nil {
			t.Fatalf("re-encode of decoded packet failed: %v", encErr)
		}
		p2, n2, decErr := Decode(wire)
		if decErr != nil {
			t.Fatalf("re-decode failed: %v", decErr)
		}
		if n2 != len(wire) {
			t.Fatalf("re-decode consumed %d of %d", n2, len(wire))
		}
		if !reflect.DeepEqual(p, p2) {
			t.Fatalf("re-decoded packet differs")
		}
	})
}

// FuzzStreamEquivalence asserts the incremental StreamDecoder produces the
// exact same result as one-shot Decode for every byte split pattern.
func FuzzStreamEquivalence(f *testing.F) {
	for _, p := range samplePackets() {
		w, err := p.Encode(nil)
		if err != nil {
			continue
		}
		f.Add(w, uint8(1))
		f.Add(w, uint8(7))
	}
	f.Add([]byte{0x30, 0x80, 0x00}, uint8(1))
	f.Fuzz(func(t *testing.T, b []byte, split uint8) {
		defer func() {
			if r := recover(); r != nil {
				t.Fatalf("stream panicked: %v", r)
			}
		}()
		if len(b) == 0 {
			return
		}
		oneShot, oneN, oneErr := Decode(b)

		dec := NewStreamDecoder()
		step := int(split)%16 + 1
		var streamP *Packet
		var streamN int
		var streamErr error
		for off := 0; off < len(b) && streamP == nil; off += step {
			end := off + step
			if end > len(b) {
				end = len(b)
			}
			if ferr := dec.Feed(b[off:end]); ferr != nil {
				streamErr = ferr
				break
			}
			streamP, streamN, streamErr = dec.Peek()
			if streamErr != nil && ErrorCode(streamErr) != CodeTruncated {
				break
			}
			if streamErr != nil {
				streamP = nil
			}
		}

		if oneErr != nil {
			if streamErr == nil {
				// Truncated one-shot means even the full buffer was short:
				// the stream must also end truncated.
				t.Fatalf("oneshot error %v but stream succeeded", oneErr)
			}
			if ErrorCode(oneErr) != ErrorCode(streamErr) {
				t.Fatalf("error code mismatch: oneshot=%v stream=%v", oneErr, streamErr)
			}
			return
		}
		if streamErr != nil {
			t.Fatalf("oneshot succeeded but stream failed: %v", streamErr)
		}
		if oneN != streamN {
			t.Fatalf("consumed length mismatch: oneshot=%d stream=%d", oneN, streamN)
		}
		if !reflect.DeepEqual(streamP, oneShot) {
			t.Fatalf("packet mismatch between stream and one-shot decode")
		}
	})
}

// FuzzRoundTrip builds valid packets from fuzz-driven field choices and
// checks encode -> decode -> encode stability.
func FuzzRoundTrip(f *testing.F) {
	f.Add(uint8(3), uint16(7), "topic/a", []byte("payload"), uint8(1))
	f.Fuzz(func(t *testing.T, kind uint8, id uint16, topic string, payload []byte, qos uint8) {
		defer func() {
			if r := recover(); r != nil {
				t.Fatalf("round trip panicked: %v", r)
			}
		}()
		qos = qos % 3
		p := fuzzPacket(kind, id, topic, payload, qos)
		if p == nil {
			return
		}
		wire, err := p.Encode(nil)
		if err != nil {
			return // invalid field combinations are simply skipped
		}
		got, n, err := Decode(wire)
		if err != nil {
			t.Fatalf("decoding own encoding failed: %v", err)
		}
		if n != len(wire) {
			t.Fatalf("consumed mismatch")
		}
		wire2, err := got.Encode(nil)
		if err != nil {
			t.Fatalf("re-encode failed: %v", err)
		}
		if !equalBytes(wire, wire2) {
			t.Fatalf("canonical re-encode mismatch")
		}
	})
}

func fuzzPacket(kind uint8, id uint16, topic string, payload []byte, qos uint8) *Packet {
	id = id%1000 + 1
	switch kind % 5 {
	case 0:
		if topic == "" {
			return nil
		}
		return &Packet{
			Header: FixedHeader{Type: TypePublish},
			Publish: &Publish{
				QoS:      qos,
				Topic:    topic,
				PacketID: map[uint8]uint16{0: 0, 1: id, 2: id}[qos],
				Payload:  payload,
			},
		}
	case 1:
		return &Packet{Header: FixedHeader{Type: TypePubAck}, PubAck: &Ack{PacketID: id, ShortForm: true}}
	case 2:
		if topic == "" {
			return nil
		}
		return &Packet{
			Header: FixedHeader{Type: TypeSubscribe},
			Subscribe: &Subscribe{
				PacketID:      id,
				Subscriptions: []Subscription{{TopicFilter: topic, QoS: qos}},
			},
		}
	case 3:
		return &Packet{Header: FixedHeader{Type: TypeDisconnect}, Disconnect: &Disconnect{ShortForm: true}}
	default:
		return &Packet{Header: FixedHeader{Type: TypePingReq}, PingReq: &struct{}{}}
	}
}

func equalBytes(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

func seedWireCorpus(f *testing.F) {
	for _, p := range samplePackets() {
		w, err := p.Encode(nil)
		if err != nil {
			continue
		}
		f.Add(w)
	}
	f.Add([]byte{0x30, 0x80, 0x00})
	f.Add([]byte{0x30, 0x80, 0x80, 0x80, 0x80, 0x00})
	f.Add([]byte{0x10, 0})
	f.Add([]byte{0xF0, 0x80, 0})
}
