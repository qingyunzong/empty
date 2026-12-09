package someip_test

import (
	"fmt"

	"prescreen.local/ps-02d3d17c87/someip"
)

// A TCP receiver feeds arbitrary byte chunks into a Decoder and gets back
// whole, strictly validated messages regardless of segmentation.
func ExampleNewDecoder() {
	msg := &someip.Message{
		ServiceID:        0x1234,
		MethodID:         0x0001,
		ProtocolVersion:  someip.ProtocolVersion,
		InterfaceVersion: 1,
		MessageType:      someip.MsgTypeRequest,
		Payload:          []byte{0xde, 0xad},
	}
	frame, err := msg.MarshalBinary()
	if err != nil {
		panic(err)
	}

	dec := someip.NewDecoder(0)
	// Simulate a one-byte-at-a-time TCP stream.
	for _, b := range frame {
		dec.Write([]byte{b})
		for {
			m, err := dec.Next()
			if err != nil {
				panic(err)
			}
			if m == nil {
				break
			}
			fmt.Printf("service=0x%04x type=0x%02x payload=% x\n",
				m.ServiceID, m.MessageType, m.Payload)
		}
	}
	// Output: service=0x1234 type=0x00 payload=de ad
}
