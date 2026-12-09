package someip

import (
	"sync"
	"testing"
)

// TestConcurrentIndependentDecoders exercises the package from many goroutines
// with separate Decoders; run under -race to prove zero data races.
func TestConcurrentIndependentDecoders(t *testing.T) {
	frames := buildMessage(t, []byte("concurrent-payload"))
	sdFrame, _ := buildSD(t, sampleEntries(), sampleOptions()).MarshalBinary()

	const goroutines = 32
	const iterations = 200
	var wg sync.WaitGroup
	wg.Add(goroutines)
	for g := 0; g < goroutines; g++ {
		go func(seed int) {
			defer wg.Done()
			d := NewDecoder(0)
			for i := 0; i < iterations; i++ {
				stream := frames
				if (seed+i)%2 == 0 {
					stream = sdFrame
				}
				// Feed single bytes to maximize state transitions.
				for _, b := range stream {
					d.Write([]byte{b})
					for {
						m, err := d.Next()
						if err != nil {
							t.Errorf("decode: %v", err)
							return
						}
						if m == nil {
							break
						}
						if m.IsSD() {
							if _, err := ParseSD(m); err != nil {
								t.Errorf("sd: %v", err)
								return
							}
						}
					}
				}
				d.Reset()
			}
		}(g)
	}
	wg.Wait()
}

func BenchmarkUnmarshal(b *testing.B) {
	frame := benchFrame
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		var m Message
		if err := m.UnmarshalBinary(frame); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkDecoderStreaming(b *testing.B) {
	frame := benchFrame
	d := NewDecoder(0)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d.Write(frame)
		if _, err := d.Next(); err != nil {
			b.Fatal(err)
		}
		d.Reset()
	}
}

func BenchmarkParseSD(b *testing.B) {
	msg := benchSDMessage
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := ParseSD(msg); err != nil {
			b.Fatal(err)
		}
	}
}

var benchFrame = mustMarshal(&Message{
	ServiceID: 1, MethodID: 2, ProtocolVersion: ProtocolVersion,
	InterfaceVersion: 1, MessageType: MsgTypeRequest,
	Payload: make([]byte, 256),
})

var benchSDMessage = mustParseSD()

func mustMarshal(m *Message) []byte {
	data, err := m.MarshalBinary()
	if err != nil {
		panic(err)
	}
	return data
}

func mustParseSD() *Message {
	sd := &SDMessage{Entries: sampleEntries(), Options: sampleOptions()}
	msg := sd.Message()
	data, err := msg.MarshalBinary()
	if err != nil {
		panic(err)
	}
	var parsed Message
	if err := parsed.UnmarshalBinary(data); err != nil {
		panic(err)
	}
	return &parsed
}

func BenchmarkMarshal(b *testing.B) {
	m := &Message{
		ServiceID: 1, MethodID: 2, ProtocolVersion: ProtocolVersion,
		InterfaceVersion: 1, MessageType: MsgTypeRequest,
		Payload: make([]byte, 256),
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := m.MarshalBinary(); err != nil {
			b.Fatal(err)
		}
	}
}
