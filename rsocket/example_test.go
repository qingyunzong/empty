package rsocket_test

import (
	"fmt"

	"prescreen.local/ps-0b2ce20908/rsocket"
)

func ExampleDecoder_Feed() {
	frame := rsocket.NewRequestStreamFrame(7, rsocket.MaxDemand, []byte("route"), []byte("hello"), 0)
	wire, err := frame.EncodeTCP()
	if err != nil {
		panic(err)
	}

	decoder := rsocket.NewDecoder(rsocket.DefaultConfig())
	frames, err := decoder.Feed(wire)
	if err != nil {
		panic(err)
	}

	decoded := frames[0]
	fmt.Printf("%s stream=%d demand=%d metadata=%s data=%s\n",
		decoded.Type, decoded.StreamID, decoded.RequestN, decoded.Metadata, decoded.Data)
	// Output: REQUEST_STREAM stream=7 demand=2147483647 metadata=route data=hello
}
