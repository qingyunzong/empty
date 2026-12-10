package ringwal_test

import (
	"bytes"
	"path/filepath"
	"testing"

	"prescreen.local/ps-6f7bc61f68/ringwal"
)

func TestAliasPackageRoundTrip(t *testing.T) {
	path := filepath.Join(t.TempDir(), "alias.wal")
	writer, err := ringwal.New(path, 4096)
	if err != nil {
		t.Fatal(err)
	}
	payload := []byte("telemetry-event")
	if _, err := writer.Write(payload); err != nil {
		t.Fatal(err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	var replayed []byte
	report, err := ringwal.Replay(path, func(record ringwal.Record) error {
		replayed = append(replayed, record.Payload...)
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(report.Records) != 1 || !bytes.Equal(report.Records[0].Payload, payload) {
		t.Fatalf("unexpected report: %+v", report)
	}
	if !bytes.Equal(replayed, payload) {
		t.Fatalf("replayed payload=%q, want %q", replayed, payload)
	}
}
