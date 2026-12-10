package openvpn_test

import (
	"bytes"
	"errors"
	"fmt"

	"prescreen.local/ps-bc2ef4ac07/openvpn"
)

func ExampleDecoder() {
	sessionID := [8]byte{1, 2, 3, 4, 5, 6, 7, 8}
	remoteSessionID := [8]byte{8, 7, 6, 5, 4, 3, 2, 1}
	frame := &openvpn.Frame{
		Opcode:          openvpn.OpPControlV1,
		KeyID:           0,
		SessionID:       sessionID,
		AckIDs:          []uint32{7},
		RemoteSessionID: remoteSessionID,
		ControlPacketID: 1,
		Payload:         []byte("TLS-control"),
	}

	wire, err := openvpn.EncodeFrame(frame)
	if err != nil {
		panic(err)
	}

	decoder := openvpn.NewDecoder(bytes.NewReader(wire))
	decoded, err := decoder.Next()
	fmt.Println(decoded.Opcode, decoded.ControlPacketID, string(decoded.Payload), err)

	checker := openvpn.NewReplayChecker()
	key := openvpn.SessionKey{ConnectionID: "tcp-connection-1", SessionID: decoded.SessionID}
	fmt.Println(checker.Check(key, uint64(decoded.ControlPacketID)))
	fmt.Println(errors.Is(checker.Check(key, uint64(decoded.ControlPacketID)), openvpn.ErrReplay))

	// Output:
	// P_CONTROL_V1 1 TLS-control <nil>
	// <nil>
	// true
}
