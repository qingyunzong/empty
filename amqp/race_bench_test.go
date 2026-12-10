package amqp

import (
	"bytes"
	"sync"
	"testing"
)

func TestConcurrentDecodeRace(t *testing.T) {
	open := NewOpen("race-container")
	open.OfferedCapabilities = []Symbol{"ANON", "SHARED"}
	raw, err := MarshalValue(open)
	if err != nil {
		t.Fatal(err)
	}
	frame := frameBytes(FrameTypeAMQP, 5, raw)

	const goroutines = 32
	var wg sync.WaitGroup
	wg.Add(goroutines)
	for g := 0; g < goroutines; g++ {
		go func() {
			defer wg.Done()
			for i := 0; i < 200; i++ {
				r := NewFrameReader(bytes.NewReader(append(append([]byte{}, ProtocolHeader[:]...), frame...)), 0)
				if err := r.ReadProtocolHeader(); err != nil {
					t.Error(err)
					return
				}
				f, err := r.ReadFrame()
				if err != nil {
					t.Error(err)
					return
				}
				v, _, err := Decode(f.Body)
				if err != nil {
					t.Error(err)
					return
				}
				if v.(*Open).ContainerID != "race-container" {
					t.Error("bad decode")
				}
			}
		}()
	}
	wg.Wait()
}

func BenchmarkDecodeCompositeFrame(b *testing.B) {
	open := NewOpen("bench-container")
	open.Hostname = "example.local"
	open.IdleTimeout = 30000
	open.OfferedCapabilities = []Symbol{"ANON", "TLS"}
	open.Properties = MustMap(Symbol("product"), "bench", Symbol("version"), "1.0")
	raw, err := MarshalValue(open)
	if err != nil {
		b.Fatal(err)
	}
	frame := frameBytes(FrameTypeAMQP, 0, raw)

	b.ReportAllocs()
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	var sink int
	for i := 0; i < b.N; i++ {
		r := NewFrameReader(bytes.NewReader(frame), 0)
		f, err := r.ReadFrame()
		if err != nil {
			b.Fatal(err)
		}
		v, n, err := Decode(f.Body)
		if err != nil {
			b.Fatal(err)
		}
		sink += n
		_ = v.(*Open)
	}
	if sink == 0 {
		b.Fatal("zero work")
	}
}

func BenchmarkDecodePerformativeOnly(b *testing.B) {
	transfer := NewTransfer(7)
	transfer.DeliveryTag = Binary{1, 2, 3, 4}
	transfer.Settled = true
	raw, err := MarshalValue(transfer)
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, _, err := Decode(raw); err != nil {
			b.Fatal(err)
		}
	}
}
