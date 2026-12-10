package mpegts_test

import (
	"fmt"

	"prescreen.local/ps-9dfa21a9b1/mpegts"
)

func ExampleParseBytes() {
	raw := make([]byte, mpegts.PacketSize)
	raw[0] = mpegts.SyncByte
	raw[3] = 0x10 // adaptation_field_control=01 (payload only), CC=0
	for i := 4; i < mpegts.PacketSize; i++ {
		raw[i] = byte(i)
	}

	result, err := mpegts.ParseBytes(raw)
	if err != nil {
		panic(err)
	}
	for _, packet := range result.Packets {
		fmt.Printf("PID=%d CC=%d payload=%d\n", packet.PID, packet.ContinuityCounter, len(packet.Payload))
	}
	// Output: PID=0 CC=0 payload=184
}
