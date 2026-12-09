package rmcp_test

import (
	"fmt"

	"prescreen.local/ps-0ba8249898/rmcp"
)

// ExampleParseDatagram shows ingress validation of an ASF Presence Ping.
func ExampleParseDatagram() {
	ping := []byte{
		0x06, 0x00, 0xff, 0x06, // RMCP: version 0x06, class ASF (0x06)
		0x00, 0x00, 0x11, 0xbe, // ASF IANA Enterprise Number 4542
		0x80, 0x00, 0x00, 0x00, 0x00, // Ping Request, tag 0, length 0
	}
	pkt, err := rmcp.ParseDatagram(ping)
	if err != nil {
		panic(err)
	}
	fmt.Printf("class=%s asfType=0x%02x\n", pkt.RMCP.Class, pkt.ASF.Type)
	// Output: class=ASF asfType=0x80
}

// ExampleBuilder shows constructing a clear RMCP+ Open Session Request and
// decoding it with the same strict validator.
func ExampleBuilder() {
	raw, err := (&rmcp.Builder{
		Sequence:    0xff,
		PayloadType: rmcp.PayloadOpenSessionRequest,
		Body:        []byte{0x00, 0x03, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00},
	}).Build()
	if err != nil {
		panic(err)
	}
	pkt, err := rmcp.ParseDatagram(raw)
	if err != nil {
		panic(err)
	}
	fmt.Printf("payload=%s flags=E%d/A%d len=%d\n",
		pkt.Session.PayloadType,
		boolToInt(pkt.Session.Encrypted),
		boolToInt(pkt.Session.Authenticated),
		pkt.Session.PayloadLength)
	// Output: payload=Open Session Request flags=E0/A0 len=8
}

func boolToInt(v bool) int {
	if v {
		return 1
	}
	return 0
}
