package eigrp_test

import (
	"errors"
	"fmt"
	"io"

	"prescreen.local/ps-b19f01aaca/eigrp"
)

// ExampleDecoder shows embedding the streaming decoder in a collector
// that receives arbitrarily fragmented EIGRP bytes.
func ExampleDecoder() {
	// One decoder per worker/autonomous-system; cap working memory at 1 MiB.
	dec := eigrp.NewDecoderWithMemory(1 << 20)

	chunks := [][]byte{
		// In production these come from a socket or reassembly buffer.
	}

	for _, chunk := range chunks {
		if _, err := dec.Write(chunk); err != nil {
			// Memory ceiling or prior fatal rejection.
			fmt.Println("write rejected:", err)
			return
		}
		for {
			pkt, err := dec.Next()
			if errors.Is(err, eigrp.ErrNeedMore) || err == io.EOF {
				break
			}
			if err != nil {
				var reject *eigrp.RejectError
				if errors.As(err, &reject) {
					fmt.Printf("rejected frame at offset %d: %v\n",
						reject.Offset, reject.Err)
				}
				return
			}
			// Only fully validated packets reach the routing view.
			_ = pkt.Header.ASNumber
		}
	}

	// Signal stream end so a held partial frame is reported as truncation.
	_ = dec.Close()

	// One-shot parsing is also available.
	frame := []byte{}
	if _, err := eigrp.Unmarshal(frame); errors.Is(err, eigrp.ErrShortPacket) {
		fmt.Println("short packet rejected safely")
	}

	// Output: short packet rejected safely
}

// ExamplePacketMarshal shows building and encoding a packet.
func ExamplePacket_Marshal() {
	pkt := &eigrp.Packet{
		Header: eigrp.Header{
			Version: eigrp.ProtocolVersion,
			Opcode:  eigrp.OpcodeHello,
			SeqNum:  1,
		},
		TLV: []eigrp.TLV{
			&eigrp.SoftwareVersionTLV{
				IOSMajorVersion: 15, EIGRPMajorVersion: 2,
			},
		},
	}
	wire, err := pkt.Marshal()
	if err != nil {
		fmt.Println("marshal error:", err)
		return
	}
	fmt.Printf("encoded %d bytes with checksum 0x%04x\n",
		len(wire), pkt.Header.Checksum)

	// The checksum is computed into the wire frame; re-parsing succeeds.
	if _, err := eigrp.Unmarshal(wire); err != nil {
		fmt.Println("re-decode error:", err)
	}
	// Output: encoded 29 bytes with checksum 0x0000
}
