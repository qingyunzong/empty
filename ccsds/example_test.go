package ccsds_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"

	"prescreen.local/ps-1e74f9fd1f/ccsds"
)

func ExampleStream() {
	first := &ccsds.Packet{
		Header: ccsds.Header{
			APID:             42,
			Flags:            ccsds.FlagsFirst,
			SequenceCount:    1,
			PacketDataLength: 2,
		},
		Data: []byte("Hel"),
	}
	last := &ccsds.Packet{
		Header: ccsds.Header{
			APID:             42,
			Flags:            ccsds.FlagsLast,
			SequenceCount:    2,
			PacketDataLength: 2,
		},
		Data: []byte("lo!"),
	}

	var wire bytes.Buffer
	encoder := ccsds.NewEncoder(&wire)
	if err := encoder.Encode(first); err != nil {
		panic(err)
	}
	if err := encoder.Encode(last); err != nil {
		panic(err)
	}

	stream := ccsds.NewStream(&wire)
	for {
		message, err := stream.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			panic(err)
		}
		fmt.Println(string(message.Data))
	}

	// Output: Hello!
}
