package turn

import (
	"encoding/binary"
	"testing"

	"prescreen.local/ps-a0cd69618e/stun"
)

func TestUnknownComprehensionRequiredAttribute(t *testing.T) {
	srv, sink, _ := newTestServer(t)
	tuple := testTuple()

	txn, _ := stun.NewTransactionID()
	msg := stun.NewMessage(stun.MethodAllocate, stun.ClassRequest, txn)
	// 0x0023 is an unassigned comprehension-required attribute type.
	msg.Add(uint16(0x0023), []byte{0, 0, 0, 0})
	wire, err := msg.Marshal(nil, true)
	if err != nil {
		t.Fatal(err)
	}
	srv.HandleClientPacket(tuple, wire)
	resp, ok := sink.pop()
	if !ok {
		t.Fatal("expected 420 response")
	}
	parsed := parseResponse(t, resp.client)
	requireError(t, parsed, 420)
	unknown, found := parsed.Get(stun.AttrUnknownAttributes)
	if !found || len(unknown.Raw) < 2 || binary.BigEndian.Uint16(unknown.Raw[:2]) != 0x0023 {
		t.Fatalf("UNKNOWN-ATTRIBUTES missing or wrong: % x", unknown.Raw)
	}
}
