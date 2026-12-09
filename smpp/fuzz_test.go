package smpp_test

import (
	"bytes"
	"testing"

	"prescreen.local/ps-5199108a7a/smpp"
)

func FuzzDecodePDURoundTrip(f *testing.F) {
	f.Add(benchmarkFrame)
	f.Add(genericFrame(smpp.CommandEnquireLink, 1, nil))

	f.Fuzz(func(t *testing.T, data []byte) {
		pdu, err := smpp.DecodePDU(data)
		if err != nil {
			return
		}
		encoded, err := smpp.EncodePDU(pdu)
		if err != nil {
			t.Fatalf("EncodePDU after successful decode: %v", err)
		}
		if !bytes.Equal(encoded, data) {
			t.Fatalf("successful decode did not round-trip exactly: input=%x output=%x", data, encoded)
		}
	})
}

func FuzzIncrementalPush(f *testing.F) {
	f.Add(benchmarkFrame)

	f.Fuzz(func(t *testing.T, data []byte) {
		decoder := smpp.NewIncrementalDecoder()
		pdus, err := decoder.Push(data)
		if err != nil {
			decoder.Reset()
			return
		}
		for _, pdu := range pdus {
			if pdu == nil || len(pdu.Raw) < smpp.HeaderSize {
				t.Fatalf("invalid emitted PDU: %+v", pdu)
			}
		}
		if _, err := decoder.Push(nil); err != nil {
			t.Fatalf("empty Push returned error: %v", err)
		}
	})
}
