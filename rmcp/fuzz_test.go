package rmcp_test

import (
	"bytes"
	"testing"

	"prescreen.local/ps-0ba8249898/rmcp"
)

// FuzzParse feeds arbitrary bytes to every parse entry configuration. The
// invariant is: malformed input yields an error, never a panic or a runtime
// slice bounds failure. Run with:
//
//	go test -race -fuzz=FuzzParse -fuzztime=30s ./rmcp/
func FuzzParse(f *testing.F) {
	f.Add(asfPingGolden)
	f.Add([]byte{0x06, 0x00, 0x00, 0x07, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08})
	f.Add(authFuzzSeed())
	f.Add([]byte{0x06, 0x00, 0x00, 0x87})
	f.Add([]byte{0x06, 0x00, 0xff, 0x06, 0x00, 0x00, 0x11, 0xbe, 0x81, 0x01, 0x00, 0x00, 0x10})

	f.Fuzz(func(t *testing.T, data []byte) {
		assertNoPanic := func(name string, fn func() error) {
			t.Helper()
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("%s panicked on %d bytes: %v", name, len(data), r)
				}
			}()
			_ = fn()
		}
		assertNoPanic("Parse", func() error { _, err := rmcp.Parse(data); return err })
		assertNoPanic("Parse-tag12", func() error {
			_, err := rmcp.Parse(data, rmcp.WithIntegrityTagLength(12))
			return err
		})
		assertNoPanic("Parse-noblock", func() error {
			_, err := rmcp.Parse(data, rmcp.WithConfidentialityBlockSize(0), rmcp.WithIntegrityAlignmentCheck(false))
			return err
		})
		assertNoPanic("Validate", func() error { return rmcp.Validate(data) })
	})
}

func authFuzzSeed() []byte {
	raw, err := (&rmcp.Builder{
		Sequence:       0xff,
		PayloadType:    rmcp.PayloadIPMI,
		Encrypted:      true,
		Authenticated:  true,
		SessionID:      0x01020304,
		SequenceNumber: 0x00000007,
		Body:           bytes.Repeat([]byte{0x5a}, 32),
		IntegrityTag:   bytes.Repeat([]byte{0xa5}, 12),
	}).Build(rmcp.WithIntegrityTagLength(12), rmcp.WithConfidentialityBlockSize(16))
	if err != nil {
		panic(err)
	}
	return raw
}
