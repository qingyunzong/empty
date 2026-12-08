package fix44_test

import (
	"fmt"

	"prescreen.local/ps-e60d364dfe/fix44"
)

func ExampleStreamDecoder() {
	frame, err := fix44.Encode(
		fix44.NewMessage("D").AddString(11, "ORDER-1"),
	)
	if err != nil {
		panic(err)
	}

	decoder := fix44.NewStreamDecoder()
	// Any byte boundary is valid; here the frame is split after byte 7.
	if _, err := decoder.Write(frame[:7]); err != nil {
		panic(err)
	}
	if _, err := decoder.Write(frame[7:]); err != nil {
		panic(err)
	}
	if err := decoder.Close(); err != nil {
		panic(err)
	}

	message, err := decoder.Next()
	if err != nil {
		panic(err)
	}
	msgType, _ := message.MsgType()
	orderID, _ := message.GetString(11)
	fmt.Println(msgType, orderID)
	// Output: D ORDER-1
}
