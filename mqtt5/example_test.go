package mqtt5_test

import (
	"errors"
	"fmt"

	"prescreen.local/ps-15de4450fb/mqtt5"
)

func ExampleStreamDecoder() {
	// A PUBLISH (QoS 1) followed by a PINGREQ.
	pub, err := (&mqtt5.Packet{
		Header:  mqtt5.FixedHeader{Type: mqtt5.TypePublish, Flags: 0x02},
		Publish: &mqtt5.Publish{QoS: 1, Topic: "a/b", PacketID: 256, Properties: &mqtt5.Properties{}},
	}).Encode(nil)
	if err != nil {
		panic(err)
	}
	wire := append(pub, 0xC0, 0x00)

	dec := mqtt5.NewStreamDecoder()
	var decoded []mqtt5.PacketType
	// Feed one byte at a time: the decoder must reassemble both packets
	// regardless of the segmenting chosen by TCP.
	for i := 0; i < len(wire); i++ {
		if err := dec.Feed(wire[i : i+1]); err != nil {
			panic(err)
		}
		for {
			p, err := dec.Next()
			if errors.Is(err, mqtt5.ErrTruncated) {
				break
			}
			if err != nil {
				panic(err)
			}
			decoded = append(decoded, p.Type())
		}
	}
	fmt.Println(decoded)
	// Output: [PUBLISH PINGREQ]
}

func ExampleErrorCode() {
	// Non-minimal remaining length: value 0 encoded as 0x80 0x00.
	_, _, err := mqtt5.Decode([]byte{0x30, 0x80, 0x00})
	var pe *mqtt5.Error
	if errors.As(err, &pe) {
		fmt.Println(pe.Code, pe.Reason, errors.Is(err, mqtt5.ErrNonMinimalVBI))
	}
	// Output: NonMinimalVBI Malformed Packet true
}
