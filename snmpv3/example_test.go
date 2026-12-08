package snmpv3_test

import (
	"fmt"
	"os"

	"prescreen.local/ps-9d73755f73/snmpv3"
)

func ExampleDecodeMessage() {
	raw, err := os.ReadFile("testdata/bench-trap.der")
	if err != nil {
		panic(err)
	}

	message, err := snmpv3.DecodeMessage(raw)
	if err != nil {
		panic(err)
	}

	pdu := message.ScopedPDU.PDU
	fmt.Println(pdu.Type)
	fmt.Println(pdu.VariableBindings[0].Name)
	fmt.Println(pdu.VariableBindings[3].Value)

	// Output:
	// SNMPv2Trap
	// 1.3.6.1.2.1.1.3.0
	// 192.168.1.10
}
