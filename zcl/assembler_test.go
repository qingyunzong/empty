package zcl

import (
	"math/rand"
	"sync"
	"testing"
)

// buildReportStream returns a buffer of several concatenated report records.
func buildReportStream(t *testing.T) []byte {
	t.Helper()
	w := NewWriter(0)
	if err := EncodeAttributeReports(w, sampleReports()); err != nil {
		t.Fatal(err)
	}
	// Add a second batch to make a multi-unit stream.
	more := []AttributeReport{
		{AttributeID: 0x0200, DataType: TypeUint64, Value: uint64(99)},
		{AttributeID: 0x0201, DataType: TypeOctetString,
			Value: OctetString{Data: []byte{9, 8, 7}}},
	}
	if err := EncodeAttributeReports(w, more); err != nil {
		t.Fatal(err)
	}
	return w.Bytes()
}

func decodeReportUnit(buf []byte) (AttributeReport, int, error) {
	return DecodeAttributeReport(buf)
}

func TestAssemblerWholeBuffer(t *testing.T) {
	raw := buildReportStream(t)
	asm := NewAssembler(DecodeFunc[AttributeReport](decodeReportUnit))
	units, err := asm.Feed(raw)
	if err != nil {
		t.Fatalf("feed whole: %v", err)
	}
	if asm.Buffered() != 0 {
		t.Fatalf("buffered = %d, want 0", asm.Buffered())
	}
	want, err := DecodeAttributeReports(raw)
	if err != nil {
		t.Fatal(err)
	}
	if len(units) != len(want) {
		t.Fatalf("units = %d, want %d", len(units), len(want))
	}
}

func TestAssemblerByteAtATimeEquivalence(t *testing.T) {
	raw := buildReportStream(t)
	want, err := DecodeAttributeReports(raw)
	if err != nil {
		t.Fatal(err)
	}

	asm := NewAssembler(DecodeFunc[AttributeReport](decodeReportUnit))
	var got []AttributeReport
	for _, b := range raw {
		units, err := asm.Feed([]byte{b})
		if err != nil {
			t.Fatalf("byte feed: %v", err)
		}
		got = append(got, units...)
	}
	if !reflectReports(got, want) {
		t.Fatalf("byte-at-a-time mismatch:\n got %#v\nwant %#v", got, want)
	}
}

func TestAssemblerRandomPartitionsEquivalence(t *testing.T) {
	raw := buildReportStream(t)
	want, err := DecodeAttributeReports(raw)
	if err != nil {
		t.Fatal(err)
	}
	rng := rand.New(rand.NewSource(42))
	for trial := 0; trial < 50; trial++ {
		asm := NewAssembler(DecodeFunc[AttributeReport](decodeReportUnit))
		var got []AttributeReport
		for pos := 0; pos < len(raw); {
			step := 1 + rng.Intn(4)
			end := pos + step
			if end > len(raw) {
				end = len(raw)
			}
			units, err := asm.Feed(raw[pos:end])
			if err != nil {
				t.Fatalf("trial %d: %v", trial, err)
			}
			got = append(got, units...)
			pos = end
		}
		if !reflectReports(got, want) {
			t.Fatalf("trial %d partition mismatch", trial)
		}
	}
}

func TestAssemblerPartialThenComplete(t *testing.T) {
	raw := buildReportStream(t)
	asm := NewAssembler(DecodeFunc[AttributeReport](decodeReportUnit))
	// Feed a strict prefix: nothing should emit, bytes stay buffered.
	half := len(raw) / 2
	units, err := asm.Feed(raw[:half])
	if err != nil {
		t.Fatal(err)
	}
	want, _ := DecodeAttributeReports(raw)
	if len(units) > len(want) {
		t.Fatal("partial feed emitted too many units")
	}
	rest, err := asm.Feed(raw[half:])
	if err != nil {
		t.Fatal(err)
	}
	total := append(append([]AttributeReport{}, units...), rest...)
	if !reflectReports(total, want) {
		t.Fatal("split feed did not reconstruct the stream")
	}
	if asm.Buffered() != 0 {
		t.Fatal("assembler should drain fully")
	}
}

func TestAssemblerSurfacesStructuralError(t *testing.T) {
	asm := NewAssembler(DecodeFunc[AttributeReport](decodeReportUnit))
	// Valid first record, then a record with an unknown type.
	w := NewWriter(0)
	_ = EncodeAttributeReport(w,
		AttributeReport{AttributeID: 1, DataType: TypeUint8, Value: uint64(1)})
	bad := append(w.Bytes(), []byte{0x02, 0x00, 0x77}...)
	units, err := asm.Feed(bad)
	if err == nil {
		t.Fatal("expected structural error, got nil")
	}
	if len(units) != 1 {
		t.Fatalf("expected 1 unit before error, got %d", len(units))
	}
}

// TestConcurrentDecode exercises many goroutines decoding independent and
// shared read-only inputs. Run with -race to verify zero data races and no
// panics across all codecs.
func TestConcurrentDecode(t *testing.T) {
	reportRaw := buildReportStream(t)
	ow := NewWriter(0)
	_ = EncodeSubElements(ow, sampleSubElements())
	otaRaw := ow.Bytes()
	headerRaw := func() []byte {
		fc, _ := NewFrameControl(FrameTypeProfile, true, 0, false)
		b, _ := EncodeHeader(Header{FrameControl: fc, ManufacturerCode: 0x1111,
			SequenceNumber: 1, CommandID: 2})
		return b
	}()

	const goroutines = 64
	var wg sync.WaitGroup
	wg.Add(goroutines)
	for g := 0; g < goroutines; g++ {
		go func(seed int) {
			defer wg.Done()
			asm := NewAssembler(DecodeFunc[AttributeReport](decodeReportUnit))
			for i := 0; i < 100; i++ {
				if _, err := DecodeAttributeReports(reportRaw); err != nil {
					t.Errorf("reports: %v", err)
					return
				}
				if _, err := DecodeSubElements(otaRaw); err != nil {
					t.Errorf("ota: %v", err)
					return
				}
				if _, _, err := DecodeHeader(headerRaw); err != nil {
					t.Errorf("header: %v", err)
					return
				}
				// One-byte streaming on a private assembler.
				for _, b := range reportRaw {
					if _, err := asm.Feed([]byte{b}); err != nil {
						t.Errorf("stream: %v", err)
						return
					}
				}
				asm.Reset()
			}
		}(g)
	}
	wg.Wait()
}
