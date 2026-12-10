package lisp

import (
	"net"
	"testing"
)

func TestUDPChecksum(t *testing.T) {
	// The encoder must produce the identical checksum in the emitted frame.
	ecm := sampleECM(&MapReply{Nonce: 1}, false)
	wire, err := Marshal(ecm)
	if err != nil {
		t.Fatal(err)
	}
	got := u16(wire[4+20+6:])
	if got == 0 {
		t.Fatal("encoder left the UDP checksum as zero for IPv4")
	}
	// Recompute from the wire to confirm internal consistency.
	udpHeaderCopy := append([]byte(nil), wire[4+20:4+20+8]...)
	udpHeaderCopy[6], udpHeaderCopy[7] = 0, 0
	recomputed := udpChecksum(ecm.SrcIP.To4(), ecm.DstIP.To4(), 4, udpHeaderCopy, wire[4+20+8:])
	if recomputed != got {
		t.Fatalf("checksum mismatch: wire=%04x recomputed=%04x", got, recomputed)
	}
}

func TestMaskBoundaryValid(t *testing.T) {
	cases := []struct {
		afi  AFI
		mask uint8
	}{
		{AFIIPv4, 0},
		{AFIIPv4, 32},
		{AFIIPv6, 0},
		{AFIIPv6, 128},
	}
	for _, tc := range cases {
		var eid net.IP
		if tc.afi == AFIIPv4 {
			eid = ip4(10, 0, 0, 0)
		} else {
			eid = net.ParseIP("2001:db8::")
		}
		rec := MapRecord{TTL: 1, EIDAFI: tc.afi, MaskLen: tc.mask, EID: eid}
		reply := &MapReply{Nonce: 1, Records: []MapRecord{rec}}
		wire, err := Marshal(reply)
		if err != nil {
			t.Fatalf("mask %d for AFI %d rejected: %v", tc.mask, tc.afi, err)
		}
		if _, err := DecodeFrame(wire); err != nil {
			t.Fatalf("mask %d for AFI %d decode failed: %v", tc.mask, tc.afi, err)
		}
	}
}

func TestMapRequestCountValidation(t *testing.T) {
	// IRC zero is illegal (at least one ITR-RLOC is required).
	req := sampleMapRequest(1)
	req.ITRRLOCs = req.ITRRLOCs[:0]
	if _, err := Marshal(req); err == nil {
		t.Fatal("encoder accepted zero ITR-RLOCs")
	}

	// EID count must equal IRC+1.
	req2 := sampleMapRequest(2)
	req2.EIDs = req2.EIDs[:2]
	if _, err := Marshal(req2); err == nil {
		t.Fatal("encoder accepted mismatched EID count")
	}
}

func TestRejectUnsupportedLCAF(t *testing.T) {
	// LCAF AFI 16387 must be rejected rather than mis-parsed.
	rec := buildRecordWire(t, MapRecord{TTL: 1, EIDAFI: AFI(16387), MaskLen: 24})
	// Rewrite the AFI field (last 2 bytes before EID area) to 16387.
	binaryBigEndianPut(rec[len(rec)-4-2:len(rec)-4], 16387)
	if _, err := DecodeFrame(rec); err == nil || err.(*FrameError).Kind != KindBadAFI {
		t.Fatalf("want KindBadAFI for LCAF, got %v", err)
	}
}

func binaryBigEndianPut(b []byte, v uint16) {
	b[0] = byte(v >> 8)
	b[1] = byte(v)
}
