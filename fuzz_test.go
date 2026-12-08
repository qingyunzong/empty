package ospfv3

import (
	"bytes"
	"testing"
)

func FuzzDecodeLSA(f *testing.F) {
	for _, l := range []*LSA{
		routerLSATest(f),
		networkLSATest(f),
		interAreaPrefixLSATest(f),
		intraAreaPrefixLSATest(f),
		asExternalLSATest(f),
		unknownLSATest(f),
	} {
		raw := mustMarshalLSA(f, l)
		f.Add(raw)
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		if len(data) > 1<<16 {
			t.Skip()
		}
		if err := ValidateLSA(data); err != nil {
			if _, err2 := DecodeLSA(data); err2 == nil {
				t.Fatalf("ValidateLSA rejected but DecodeLSA accepted: %v", err)
			}
			return
		}
		got, err := DecodeLSA(data)
		if err != nil {
			t.Fatalf("valid LSA failed to decode: %v", err)
		}
		out, err := got.Marshal()
		if err != nil {
			t.Fatalf("decoded LSA failed to marshal: %v", err)
		}
		if err := ValidateLSA(out); err != nil {
			t.Fatalf("re-marshalled LSA is invalid: %v", err)
		}
		if got.Header.Type.FunctionCode() == LSAFunctionIntraAreaPrefix ||
			got.Header.Type.FunctionCode() == LSAFunctionInterAreaPrefix {
			if !bytes.Equal(data, out) {
				t.Fatalf("canonical prefix LSA changed:\n got %x\nwant %x", out, data)
			}
		}
	})
}

func FuzzDecodePacket(f *testing.F) {
	for _, p := range allPacketFixtures(f) {
		f.Add(mustMarshalPacket(f, p))
	}
	f.Fuzz(func(t *testing.T, data []byte) {
		if len(data) > 1<<16 {
			t.Skip()
		}
		if err := ValidatePacket(data); err != nil {
			if _, err2 := DecodePacket(data); err2 == nil {
				t.Fatalf("ValidatePacket rejected but DecodePacket accepted: %v", err)
			}
			return
		}
		got, err := DecodePacket(data)
		if err != nil {
			t.Fatalf("valid packet failed to decode: %v", err)
		}
		out, err := got.Marshal()
		if err != nil {
			t.Fatalf("decoded packet failed to marshal: %v", err)
		}
		if err := ValidatePacket(out); err != nil {
			t.Fatalf("re-marshalled packet is invalid: %v", err)
		}
	})
}

func FuzzChecksumBoundaries(f *testing.F) {
	f.Add([]byte{0x03, 0x01, 0, 16, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0})
	f.Add([]byte{0, 1, 0, 20, 0, 0, 0, 0, 0, 0, 0, 0, 0x80, 0, 0, 0, 0, 0, 0, 20})
	f.Fuzz(func(t *testing.T, data []byte) {
		if len(data) < HeaderLen || len(data) > MaxPacketLen {
			return
		}
		_, _ = PacketChecksum(data)
		if len(data) >= LSAHeaderLen {
			_, _ = LSAChecksum(data)
		}
	})
}
