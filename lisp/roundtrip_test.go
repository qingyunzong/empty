package lisp

import (
	"bytes"
	"net"
	"testing"
)

func roundTrip(t *testing.T, m Message) Message {
	t.Helper()
	wire, err := Marshal(m)
	if err != nil {
		t.Fatalf("Marshal(%T): %v", m, err)
	}
	got, err := DecodeFrame(wire)
	if err != nil {
		t.Fatalf("DecodeFrame(%T) on %x: %v", m, wire, err)
	}
	again, err := Marshal(got)
	if err != nil {
		t.Fatalf("re-Marshal(%T): %v", got, err)
	}
	if !bytes.Equal(wire, again) {
		t.Fatalf("non-idempotent encoding for %T:\n first=%x\nsecond=%x", m, wire, again)
	}
	return got
}

func TestRoundTripAllTypes(t *testing.T) {
	req := sampleMapRequest(3)
	gotReq := roundTrip(t, req).(*MapRequest)
	if gotReq.Nonce != req.Nonce || len(gotReq.ITRRLOCs) != 3 || len(gotReq.EIDs) != 4 {
		t.Fatalf("Map-Request round trip mismatch: %+v", gotReq)
	}

	reply := sampleReply()
	gotReply := roundTrip(t, reply).(*MapReply)
	deepEqualIP(t, "Map-Reply", canonicalReply(reply), gotReply)

	reg := sampleRegister()
	gotReg := roundTrip(t, reg).(*MapRegister)
	deepEqualIP(t, "Map-Register", canonicalRegister(reg), gotReg)

	for _, xtr := range []bool{true, false} {
		note := sampleNotify(xtr)
		gotNote := roundTrip(t, note).(*MapNotify)
		deepEqualIP(t, "Map-Notify", canonicalNotify(note), gotNote)
	}

	ecm4 := sampleECM(sampleReply(), false)
	gotECM := roundTrip(t, ecm4).(*EncapsulatedControl)
	if !gotECM.SrcIP.Equal(ecm4.SrcIP) || !gotECM.DstIP.Equal(ecm4.DstIP) {
		t.Fatalf("ECM IPv4 header mismatch: %+v", gotECM)
	}

	ecm6 := sampleECM(sampleReply(), true)
	gotECM6 := roundTrip(t, ecm6).(*EncapsulatedControl)
	if gotECM6.SrcIP.To4() != nil || !bytes.Equal(gotECM6.SrcIP, net.ParseIP("2001:db8::1")) {
		t.Fatalf("ECM IPv6 header mismatch: %+v", gotECM6)
	}

	// Nested ECM: ECM carrying an ECM carrying a Map-Reply.
	nested := sampleECM(sampleECM(sampleReply(), false), false)
	roundTrip(t, nested)

	// Map-Request carrying embedded Map-Reply data.
	reqWithData := sampleMapRequest(1)
	reqWithData.MapDataPresent = true
	reqWithData.MapReply = sampleReply()
	roundTrip(t, reqWithData)

	// IPv6 locators and EIDs.
	v6Reply := &MapReply{Nonce: 7, Records: []MapRecord{sampleRecord(1, true)}}
	gotV6 := roundTrip(t, v6Reply).(*MapReply)
	deepEqualIP(t, "Map-Reply-v6", canonicalReply(v6Reply), gotV6)

	// AFI none in record EID (empty mapping) and source EID.
	empty := &MapReply{
		Nonce:   1,
		Records: []MapRecord{{TTL: 5, EIDAFI: AFINone, LocatorCount: 0}},
	}
	roundTrip(t, empty)
}

func TestMapRequestSourceEIDNone(t *testing.T) {
	req := sampleMapRequest(1)
	req.SourceEIDAFI = AFINone
	req.SourceEID = nil
	got := roundTrip(t, req).(*MapRequest)
	if got.SourceEIDAFI != AFINone || got.SourceEID != nil {
		t.Fatalf("Source-EID AFI none not preserved: %+v", got)
	}
}
