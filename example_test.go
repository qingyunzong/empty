package cyphal_test

import (
	"fmt"

	cyphal "prescreen.local/ps-9bda5bcfb9"
)

func Example() {
	// A robot control node with a 4 KiB extent and Classic CAN MTU.
	r, err := cyphal.New(cyphal.Options{
		MaxPayload:   4096,
		MaxTransfers: 16,
		MaxFrameData: 8,
	})
	if err != nil {
		panic(err)
	}

	payload := []byte("motor setpoint and status payload")
	frames, err := cyphal.EncodeTransfer(0x12345, 7, payload, 8)
	if err != nil {
		panic(err)
	}

	for _, frame := range frames {
		transfer, err := r.Push(frame)
		if err != nil {
			panic(err)
		}
		if transfer != nil {
			fmt.Printf("TID=%d frames=%d payload=%q\n",
				transfer.TransferID, transfer.Frames, transfer.Payload)
		}
	}

	// Output:
	// TID=7 frames=5 payload="motor setpoint and status payload"
}
