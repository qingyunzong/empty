package adsb_test

import (
	"fmt"

	"prescreen.local/ps-6cb019c03b/adsb"
)

func ExampleDecodeHex() {
	frame, err := adsb.DecodeHex("8D4840D6202CC371C32CE0576098")
	if err != nil {
		panic(err)
	}
	address, _ := frame.ICAO24()
	fmt.Printf("DF=%d bytes=%d ICAO=%06X CRCValid=%v\n",
		frame.DF, frame.Length, address, frame.CRCValid)
	// Output: DF=17 bytes=14 ICAO=4840D6 CRCValid=true
}

func ExampleStreamDecoder() {
	decoder := adsb.NewStreamDecoder()
	stream := []byte{
		0x8D, 0x48, 0x40, 0xD6, 0x20, 0x2C, 0xC3,
		0x71, 0xC3, 0x2C, 0xE0, 0x57, 0x60, 0x98,
	}

	// Arbitrary chunk boundaries are safe; one byte per Feed also works.
	for _, result := range decoder.Feed(stream[:7]) {
		fmt.Println(result.Frame.DF, result.Err)
	}
	for _, result := range decoder.Feed(stream[7:]) {
		fmt.Println(result.Frame.DF, result.Err)
	}

	// Output:
	// 17 <nil>
}
