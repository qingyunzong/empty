package sctp_test

import (
	"bytes"
	"errors"
	"fmt"
	"log"

	"prescreen.local/ps-f87300df05/sctp"
)

func ExampleDecodePacket() {
	sackChunk, err := sctp.SACK{
		CumulativeTSNAck: 100,
		AdvertisedRwnd:   65535,
		GapAckBlocks:     []sctp.GapAckBlock{{Start: 2, End: 4}},
		DuplicateTSNs:    []uint32{103},
	}.Chunk(0)
	if err != nil {
		log.Fatal(err)
	}

	raw, err := sctp.MarshalPacket(
		sctp.Header{SourcePort: 3868, DestinationPort: 5000, VerificationTag: 42},
		[]sctp.Chunk{sackChunk},
	)
	if err != nil {
		log.Fatal(err)
	}

	packet, err := sctp.DecodePacket(raw)
	if err != nil {
		log.Fatal(err)
	}

	parsed, err := sctp.ParseSACK(packet.Chunks[0])
	if err != nil {
		log.Fatal(err)
	}
	fmt.Printf("ports=%d->%d gaps=%d dups=%d\n",
		packet.Header.SourcePort, packet.Header.DestinationPort,
		len(parsed.GapAckBlocks), len(parsed.DuplicateTSNs))
	// Output: ports=3868->5000 gaps=1 dups=1
}

func ExampleFrameDecoder() {
	raw, err := sctp.MarshalPacket(sctp.Header{VerificationTag: 7}, nil)
	if err != nil {
		log.Fatal(err)
	}

	encoder := sctp.NewFrameEncoder()
	var stream bytes.Buffer
	if _, err := encoder.Write(&stream, raw); err != nil {
		log.Fatal(err)
	}

	decoder := sctp.NewFrameDecoder()
	// Split the frame arbitrarily; the recovered packet must be identical.
	frame := stream.Bytes()
	if _, err := decoder.Write(frame[:3]); err != nil {
		log.Fatal(err)
	}
	if _, err := decoder.Write(frame[3:]); err != nil {
		log.Fatal(err)
	}

	packet, err := decoder.Next()
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println(bytes.Equal(packet, raw))
	// Output: true
}

func ExampleWalkPacket() {
	raw, err := sctp.MarshalPacket(
		sctp.Header{VerificationTag: 1},
		[]sctp.Chunk{{Type: sctp.ChunkHeartbeat, Value: []byte("ping")}},
	)
	if err != nil {
		log.Fatal(err)
	}

	_, err = sctp.WalkPacket(raw, true, func(index int, chunk sctp.Chunk) error {
		fmt.Printf("%s: %s\n", chunk.Type, string(chunk.Value))
		return nil
	})
	if err != nil {
		log.Fatal(err)
	}
	// Output: HEARTBEAT: ping
}

func Example_malformedInput() {
	// Chunk length declared as 3, below the mandatory 4-byte chunk header.
	malformed := make([]byte, sctp.CommonHeaderLength+4)
	malformed[14] = 0x00
	malformed[15] = 0x03

	_, err := sctp.DecodePacketConfig(malformed, sctp.DecodeConfig{VerifyChecksum: false})
	fmt.Println(errors.Is(err, sctp.ErrChunkLengthTooSmall))
	// Output: true
}
