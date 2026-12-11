package xtf_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"

	"prescreen.local/ps-148f8a96e7/xtf"
)

func Example() {
	var buf bytes.Buffer
	enc, err := xtf.NewEncoder(&buf, xtf.FileHeader{NumberOfSonarCh: 2})
	if err != nil {
		panic(err)
	}
	chans := []xtf.ChannelData{
		{ChannelNumber: 0, Samples: []byte{1, 2, 3, 4}},
		{ChannelNumber: 1, Samples: []byte{5, 6, 7, 8}},
	}
	hdr := xtf.SideScanHeader{
		NumChansToFollow: 2,
		NumSamples:       4,
		PingNumber:       7,
		SampleFormat:     xtf.SampleByte,
	}
	if err := enc.WriteSideScan(hdr, chans); err != nil {
		panic(err)
	}

	dec, err := xtf.NewDecoder(bytes.NewReader(buf.Bytes()))
	if err != nil {
		panic(err)
	}
	for {
		pkt, err := dec.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			panic(err)
		}
		fmt.Printf("type=%d ping=%d channels=%d first=%d\n",
			pkt.HeaderType, pkt.SideScan.PingNumber, len(pkt.Channels), pkt.Channels[0].Samples[0])
	}
	// Output: type=0 ping=7 channels=2 first=1
}
