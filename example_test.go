package openvpnframe_test

import (
	"errors"
	"fmt"

	ovf "prescreen.local/ps-2bdb1f7495"
)

// ExampleDecode shows the intended engine integration: build a frame,
// strictly parse its header, enforce the HMAC tail boundary and feed the
// outer sequence into a concurrency-safe replay window.
func ExampleDecode() {
	local := ovf.SessionID{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08}
	remote := ovf.SessionID{0x0f, 0x0e, 0x0d, 0x0c, 0x0b, 0x0a, 0x09, 0x08}

	frame, err := ovf.EncodeControl(ovf.ControlSpec{
		Opcode:        ovf.OpcodeAckV1,
		KeyID:         0,
		LocalSession:  local,
		Sequence:      42,
		ACKs:          []uint32{39, 40, 41},
		RemoteSession: remote,
	})
	if err != nil {
		panic(err)
	}

	replay := ovf.NewReplayWindow(64)
	validator := &ovf.Validator{Replay: replay}

	decoded, err := validator.Validate(frame)
	if err != nil {
		panic(err)
	}

	fmt.Printf("opcode=%s key=%d\n", decoded.Opcode, decoded.KeyID)
	fmt.Printf("local=%s\n", decoded.LocalSession)
	fmt.Printf("sequence=%d ackCount=%d remote=%s\n",
		decoded.Sequence, decoded.AckCount, decoded.RemoteSession)
	for i := 0; i < decoded.AckCount; i++ {
		fmt.Printf("ack[%d]=%d\n", i, decoded.Header.AckID(i))
	}

	_, err = validator.Validate(frame)
	fmt.Println("replay:", errors.Is(err, ovf.ErrReplay))

	// Output:
	// opcode=P_ACK_V1 key=0
	// local=0102030405060708
	// sequence=42 ackCount=3 remote=0f0e0d0c0b0a0908
	// ack[0]=39
	// ack[1]=40
	// ack[2]=41
	// replay: true
}
