package hzcodec_test

import (
	"errors"
	"fmt"

	"prescreen.local/ps-e746b2c27a/hzcodec"
)

func Example() {
	// Build a message with a nested composite group.
	msg := hzcodec.Message{
		hzcodec.NewFrame(hzcodec.FlagUnfragmented, []byte("initial")),
		hzcodec.BeginFrame(),
		hzcodec.NewFrame(0, []byte("nested payload")),
		hzcodec.EndFrame(),
		hzcodec.NewFrame(hzcodec.FlagFinal, []byte("tail")),
	}

	wire, err := hzcodec.EncodeMessage(msg)
	if err != nil {
		panic(err)
	}

	// A proxy connection owns one decoder and feeds arbitrary chunks.
	dec, err := hzcodec.NewDecoder()
	if err != nil {
		panic(err)
	}
	messages, n, err := dec.Write(wire)
	if err != nil {
		panic(err)
	}
	fmt.Printf("consumed=%d messages=%d frames=%d\n", n, len(messages), len(messages[0]))
	fmt.Println("close:", dec.Close())

	// Malformed input is rejected at a deterministic stream offset.
	bad := hzcodec.Message{hzcodec.EndFrame()}
	if _, err := hzcodec.EncodeMessage(bad); errors.Is(err, hzcodec.ErrGroup) {
		fmt.Println("rejected unpaired end frame")
	}
	// Output:
	// consumed=55 messages=1 frames=5
	// close: <nil>
	// rejected unpaired end frame
}
