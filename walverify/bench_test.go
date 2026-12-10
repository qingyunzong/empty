package wal_test

import (
	"os"
	"path/filepath"
	"testing"

	"prescreen.local/ps-6f7bc61f68"
)

func BenchmarkThirtyThousandWrapRecovery(b *testing.B) {
	const total = 30000
	payload := make([]byte, 512)

	b.ReportAllocs()
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		path := filepath.Join(b.TempDir(), "bench.wal")
		if err := os.Remove(path); err != nil && !os.IsNotExist(err) {
			b.Fatal(err)
		}
		writer, err := wal.Open(wal.Config{
			Path:       path,
			Capacity:   256 << 10,
			MaxPayload: 512,
		})
		if err != nil {
			b.Fatal(err)
		}
		for i := 0; i < total; i++ {
			size := 1 + (i*37)%240
			for j := 0; j < size; j++ {
				payload[j] = byte(i*17 + j*31)
			}
			if _, err := writer.Append(payload[:size]); err != nil {
				b.Fatal(err)
			}
		}
		if err := writer.Close(); err != nil {
			b.Fatal(err)
		}
		report, err := wal.Recover(path)
		if err != nil {
			b.Fatal(err)
		}
		if len(report.Records) == 0 || report.Cycle == 0 {
			b.Fatalf("empty recovery report: %+v", report)
		}
	}
}
