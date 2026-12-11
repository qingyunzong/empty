package adsb_test

import (
	"testing"

	rootadsb "prescreen.local/ps-6cb019c03b"
	subadsb "prescreen.local/ps-6cb019c03b/adsb"
)

func TestRootAndSubpackageImports(t *testing.T) {
	frame, err := rootadsb.DecodeHex("8D4840D6202CC371C32CE0576098")
	if err != nil || !frame.CRCValid || frame.DF != 17 {
		t.Fatalf("root decode failed: frame=%+v err=%v", frame, err)
	}

	subFrame, err := subadsb.DecodeHex("8D40621D58C382D690C8AC2863A7")
	if err != nil || !subFrame.CRCValid {
		t.Fatalf("subpackage decode failed: %v", err)
	}

	decoder := rootadsb.NewDecoder()
	results := decoder.Feed(subFrame.Raw())
	if len(results) != 1 || results[0].Err != nil {
		t.Fatalf("root decoder result = %+v", results)
	}
}
