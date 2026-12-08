package bgp_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"

	"prescreen.local/ps-70215c6510/bgp"
)

func ExampleStreamDecoder() {
	open := bgp.NewOpen(650000, [4]byte{10, 0, 0, 1}, 90)
	open.AddMPCapability(bgp.AFIIPv6, bgp.SAFIUnicast)
	openWire, err := open.Encode()
	if err != nil {
		panic(err)
	}

	update := &bgp.UpdateMessage{
		HasOrigin: true,
		Origin:    0,
		ASPath: &bgp.ASPath{Width: 4, Segments: []bgp.ASPathSegment{
			{Type: bgp.ASPathSegmentSequence, ASNs: []uint32{650000}},
		}},
		NextHop:      []byte{192, 168, 1, 1},
		HasLocalPref: true,
		LocalPref:    100,
		NLRI: []bgp.Prefix{
			{AFI: bgp.AFIIPv4, Bits: 24, Bytes: []byte{10, 0, 0}},
		},
	}
	updateWire, err := (&bgp.Message{Type: bgp.TypeUpdate, Update: update}).Encode()
	if err != nil {
		panic(err)
	}

	decoder := bgp.NewStreamDecoder(
		bytes.NewReader(append(append([]byte{}, openWire...), updateWire...)),
		bgp.WithStreamBufferPool(bgp.NewBufferPool()),
	)
	for {
		message, decodeErr := decoder.Next()
		if errors.Is(decodeErr, io.EOF) {
			break
		}
		if decodeErr != nil {
			var bgpErr *bgp.BGPError
			if errors.As(decodeErr, &bgpErr) {
				fmt.Println("action:", bgpErr.Action)
			}
			break
		}
		fmt.Println("message type:", message.Type)
		message.Release()
	}

	// Output:
	// message type: 1
	// message type: 2
}
