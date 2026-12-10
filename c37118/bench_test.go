package c37118_test

import (
	"testing"
	"time"

	"prescreen.local/ps-e76d440f2c/c37118"
)

// dataOnlyStream builds cfg + n identical small data frames.
func dataOnlyStream(t testing.TB, n int) ([]byte, int) {
	t.Helper()
	cfg := &c37118.ConfigFrame{
		Header: c37118.Header{IDCode: 1, Version: 2},
		Kind:   c37118.FrameConfig2,
		Stations: []c37118.StationConfig{{
			Name:        "BENCH",
			IDCode:      1,
			Format:      0,
			PhasorNames: []string{"V"},
			PhUnits:     []uint16{0},
		}},
		TimeBase: 1000000,
		DataRate: 100,
	}
	df := &c37118.DataFrame{
		Header: c37118.Header{IDCode: 1, Version: 2},
		Stations: []c37118.DataStation{{
			Format:  0,
			Phasors: []c37118.Phasor{{Real: 100, Imag: -50}},
		}},
	}
	cfgWire := mustMarshal(t, cfg)
	dfWire := mustMarshal(t, df)
	stream := make([]byte, 0, len(cfgWire)+n*len(dfWire))
	stream = append(stream, cfgWire...)
	for i := 0; i < n; i++ {
		stream = append(stream, dfWire...)
	}
	return stream, n + 1
}

func decodeAll(t testing.TB, stream []byte) int {
	t.Helper()
	d := c37118.NewDecoder()
	frames := 0
	for off := 0; off < len(stream); off += 1 << 20 {
		end := off + 1<<20
		if end > len(stream) {
			end = len(stream)
		}
		if _, err := d.Write(stream[off:end]); err != nil {
			t.Fatalf("write: %v", err)
		}
		for {
			_, err := d.Next()
			if err == c37118.ErrNeedMoreData {
				break
			}
			if err != nil {
				continue // rejections
			}
			frames++
		}
	}
	return frames
}

// TestThroughputFloor requires sustained decoding of at least 200k frames
// per second on a single core, per the acceptance target.
func TestThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("skipping throughput check in short mode")
	}
	stream, want := dataOnlyStream(t, 1_000_000)
	start := time.Now()
	got := decodeAll(t, stream)
	el := time.Since(start)
	if got != want {
		t.Fatalf("decoded %d frames, want %d", got, want)
	}
	rate := float64(got) / el.Seconds()
	t.Logf("decoded %d frames in %v: %.0f frames/s", got, el, rate)
	if rate < 200_000 {
		t.Fatalf("throughput %.0f frames/s below 200k frames/s floor", rate)
	}
}

func BenchmarkDecodeDataFrames(b *testing.B) {
	stream, _ := dataOnlyStream(b, 200_000)
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	frames := 0
	start := time.Now()
	for i := 0; i < b.N; i++ {
		frames += decodeAll(b, stream)
	}
	b.StopTimer()
	b.ReportMetric(float64(frames)/time.Since(start).Seconds(), "frames/s")
}

func BenchmarkDecodeMixed(b *testing.B) {
	cfg := mustMarshal(b, testConfig())
	data := mustMarshal(b, testDataFrame())
	hdr := mustMarshal(b, testHeaderFrame())
	cmd := mustMarshal(b, testExtCommandFrame())
	var unit []byte
	unit = append(unit, cfg...)
	for i := 0; i < 100; i++ {
		unit = append(unit, data...)
	}
	unit = append(unit, hdr...)
	unit = append(unit, cmd...)
	var stream []byte
	for len(stream) < 4<<20 {
		stream = append(stream, unit...)
	}
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	frames := 0
	start := time.Now()
	for i := 0; i < b.N; i++ {
		frames += decodeAll(b, stream)
	}
	b.StopTimer()
	b.ReportMetric(float64(frames)/time.Since(start).Seconds(), "frames/s")
}
