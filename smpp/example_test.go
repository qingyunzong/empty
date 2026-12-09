package smpp_test

import (
	"bytes"
	"fmt"

	"prescreen.local/ps-5199108a7a/smpp"
)

func ExampleDecoder() {
	message := &smpp.Message{
		CommandID:             smpp.CommandSubmitSM,
		ServiceType:           "",
		SourceAddressTON:      1,
		SourceAddressNPI:      1,
		SourceAddress:         "10086",
		DestinationAddressTON: 1,
		DestinationAddressNPI: 1,
		DestinationAddress:    "13800138000",
		RegisteredDelivery:    1,
		DataCoding:            0,
		ShortMessage:          []byte("hello"),
	}
	frame, err := smpp.EncodeMessage(message, 1)
	if err != nil {
		panic(err)
	}

	decoder := smpp.NewDecoder(bytes.NewReader(frame))
	pdu, err := decoder.ReadPDU()
	if err != nil {
		panic(err)
	}
	fmt.Println(pdu.CommandID, pdu.SequenceNumber, string(pdu.Message.ShortMessage))

	// Output: submit_sm 1 hello
}
