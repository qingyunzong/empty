package srtcodec_test

import (
	"bytes"
	"encoding/hex"
	"errors"
	"fmt"
	"io"

	"prescreen.local/ps-1cdc282b4f/srtcodec"
)

func ExampleEncode() {
	pkt := &srtcodec.Packet{
		Type:     srtcodec.PacketData,
		SeqNo:    42,
		Socket:   7,
		Position: srtcodec.PositionSolo,
		Payload:  []byte{0xca, 0xfe},
	}
	raw, err := srtcodec.Encode(pkt)
	if err != nil {
		panic(err)
	}
	fmt.Println(hex.EncodeToString(raw))
	// Output: 0000002ac00000000000000000000007cafe
}

func ExampleDecoder() {
	first, err := srtcodec.Encode(&srtcodec.Packet{
		Type: srtcodec.PacketKeepAlive, SeqNo: 1, Socket: 7,
	})
	if err != nil {
		panic(err)
	}
	stream := append(srtcodec.Frame(first), srtcodec.Frame(first)...)

	dec, err := srtcodec.NewDecoder(bytes.NewReader(stream))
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
		fmt.Println(pkt.Type, pkt.SeqNo)
	}
	// Output:
	// keepalive 1
	// keepalive 1
}
