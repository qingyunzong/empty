package ethercat_test

import (
	"bytes"
	"fmt"
	"io"
	"log"

	ec "prescreen.local/ps-6ac3d0dbff/ethercat"
)

func Example() {
	frame, err := ec.EncodeFrame(nil, []ec.Datagram{
		{Command: ec.CmdAPRD, Index: 0, Address: 0x0001_0100, Data: []byte{0xDE, 0xAD}, WKC: 1},
		{Command: ec.CmdLRW, Index: 1, Address: 0x1000, Data: make([]byte, 4), WKC: 2},
	})
	if err != nil {
		log.Fatal(err)
	}

	// Reusable destination keeps the hot path allocation-free.
	datagrams := make([]ec.Datagram, 0, 16)
	got, err := ec.DecodeFrameInto(frame, datagrams, ec.Policy{
		CheckWKC: func(d *ec.Datagram) error {
			if d.Command == ec.CmdLRW {
				return d.CheckWKC(1) // LRW contributes 2 per participant
			}
			return d.CheckWKC(1)
		},
	})
	if err != nil {
		log.Fatal(err)
	}
	for _, d := range got {
		fmt.Printf("%s idx=%d more=%t wkc=%d\n", d.Command, d.Index, d.More, d.WKC)
	}

	// Streaming form for a continuous tap of concatenated frames.
	dec := ec.NewStreamDecoder(bytes.NewReader(append(frame, frame...)))
	var dg ec.Datagram
	for dec.Next(&dg) {
		_ = dg
	}
	if err := dec.Err(); err != io.EOF {
		log.Fatal(err)
	}
	// Output:
	// APRD idx=0 more=true wkc=1
	// LRW idx=1 more=false wkc=2
}
