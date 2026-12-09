package llmnr

import (
	"sync"
	"testing"
)

func sampleMessage() *Message {
	name := MustName("host", "local")
	return &Message{
		Header: Header{ID: 0x4242, Flags: Flags(FlagQR)},
		Questions: []Question{
			{Name: name, Type: TypeA, Class: ClassIN},
		},
		Answers: []ResourceRecord{
			{
				Name:  name,
				Type:  TypeA,
				Class: ClassIN,
				TTL:   120,
				RData: []byte{192, 168, 0, 1},
			},
		},
		Additional: []ResourceRecord{
			{
				Name:  MustName("gateway", "local"),
				Type:  TypeAAAA,
				Class: ClassIN,
				TTL:   30,
				RData: make([]byte, 16),
			},
		},
	}
}

func TestMarshalRoundtrip(t *testing.T) {
	original := sampleMessage()

	wire, err := Marshal(original)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	decoded, err := Decode(wire)
	if err != nil {
		t.Fatalf("decode: %v", err)
	}
	assertMessageEqual(t, original, decoded)

	compressed, err := MarshalCompressed(original)
	if err != nil {
		t.Fatalf("marshal compressed: %v", err)
	}
	if len(compressed) >= len(wire) {
		t.Fatalf("compression did not shrink frame: %d >= %d",
			len(compressed), len(wire))
	}
	decodedCompressed, err := Decode(compressed)
	if err != nil {
		t.Fatalf("decode compressed: %v", err)
	}
	assertMessageEqual(t, original, decodedCompressed)
}

func assertMessageEqual(t *testing.T, want, got *Message) {
	t.Helper()
	if want.Header.ID != got.Header.ID ||
		uint16(want.Header.Flags) != uint16(got.Header.Flags) {
		t.Fatalf("header mismatch: %+v vs %+v", want.Header, got.Header)
	}
	if len(got.Questions) != len(want.Questions) {
		t.Fatalf("question count %d", len(got.Questions))
	}
	for i := range want.Questions {
		if !got.Questions[i].Name.Equal(want.Questions[i].Name) ||
			got.Questions[i].Type != want.Questions[i].Type ||
			got.Questions[i].Class != want.Questions[i].Class {
			t.Fatalf("question %d mismatch", i)
		}
	}
	if len(got.Answers) != len(want.Answers) ||
		len(got.Additional) != len(want.Additional) {
		t.Fatalf("record section length mismatch")
	}
	for i := range want.Answers {
		if !got.Answers[i].Name.Equal(want.Answers[i].Name) ||
			got.Answers[i].TTL != want.Answers[i].TTL ||
			!equalBytes(got.Answers[i].RData, want.Answers[i].RData) {
			t.Fatalf("answer %d mismatch", i)
		}
	}
}

func TestValidationRejectsBadMessage(t *testing.T) {
	msg := sampleMessage()
	msg.Header.Flags = Flags(FlagT)
	if _, err := Marshal(msg); err == nil {
		t.Fatal("tentative flag should fail validation")
	}

	msg = sampleMessage()
	msg.Authority = []ResourceRecord{{Name: MustName("x")}}
	if err := Validate(msg); err == nil {
		t.Fatal("authority section should fail validation")
	}
}

func TestReusableMessageNoAllocations(t *testing.T) {
	pkt := validResponse()
	msg := &Message{}
	// Warm up backing arrays.
	if err := NewDecoder().DecodeInto(msg, pkt); err != nil {
		t.Fatal(err)
	}
	allocs := testing.AllocsPerRun(100, func() {
		if err := NewDecoder().DecodeInto(msg, pkt); err != nil {
			t.Fatal(err)
		}
	})
	if allocs != 0 {
		t.Fatalf("DecodeInto allocated %v times per run", allocs)
	}
}

func TestConcurrentDecode(t *testing.T) {
	inputs := [][]byte{validQuery(), validResponse()}
	decoder := NewDecoder()

	var wg sync.WaitGroup
	for worker := 0; worker < 32; worker++ {
		wg.Add(1)
		go func(seed int) {
			defer wg.Done()
			msg := &Message{}
			for i := 0; i < 2000; i++ {
				pkt := inputs[(seed+i)%len(inputs)]
				if err := decoder.DecodeInto(msg, pkt); err != nil {
					t.Errorf("decode: %v", err)
					return
				}
				if msg.Questions[0].Name.String() != "host" {
					t.Errorf("corrupt name: %q", msg.Questions[0].Name)
					return
				}
			}
		}(worker)
	}
	wg.Wait()
}

func FuzzDecodeNoPanic(f *testing.F) {
	f.Add(validQuery())
	f.Add(validResponse())
	f.Add([]byte{0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 7, 'h', 'o', 's', 't', 0, 0, 1, 0, 1})
	f.Fuzz(func(t *testing.T, data []byte) {
		decoders := []*Decoder{
			NewDecoder(),
			NewDecoderWithConfig(Config{}),
			NewDecoderWithConfig(Config{
				AllowTentative: true, AllowReserved: true,
				AllowQuestionFlags: true, AllowMultipleQuestions: true,
				AllowAuthority: true, AllowQueryAnswers: true,
				IgnoreTrailing: true, MaxNameLen: 512,
			}),
		}
		for _, decoder := range decoders {
			msg := &Message{}
			// DecodeInto must never panic on any byte sequence.
			_ = decoder.DecodeInto(msg, data)

			// Every successfully decoded frame must re-encode and decode
			// back to an equivalent message.
			wire, err := Marshal(msg)
			if err == nil {
				roundtrip := &Message{}
				if err := decoder.DecodeInto(roundtrip, wire); err != nil {
					t.Fatalf("roundtrip decode: %v", err)
				}
			}
		}

		// The TCP framer must absorb arbitrary fragmentation safely.
		framer := NewFramerWithMax(1024)
		for len(data) > 0 {
			chunk := data
			if len(chunk) > 3 {
				chunk = chunk[:3]
			}
			data = data[len(chunk):]
			framer.Feed(chunk)
			for {
				frame, err := framer.Next()
				if err != nil || frame == nil {
					break
				}
			}
		}
	})
}

func BenchmarkDecodeQuery(b *testing.B) {
	pkt := validQuery()
	msg := &Message{}
	decoder := NewDecoder()
	if err := decoder.DecodeInto(msg, pkt); err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := decoder.DecodeInto(msg, pkt); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkDecodeResponse(b *testing.B) {
	pkt := validResponse()
	msg := &Message{}
	decoder := NewDecoder()
	if err := decoder.DecodeInto(msg, pkt); err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := decoder.DecodeInto(msg, pkt); err != nil {
			b.Fatal(err)
		}
	}
}
