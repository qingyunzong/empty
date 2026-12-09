package llmnr_test

import (
	"fmt"

	"prescreen.local/ps-2fa3b1eda6/llmnr"
)

func ExampleDecode() {
	// Minimal LLMNR query for "host" / IN A with a 12-byte header.
	packet := []byte{
		0x12, 0x34, // ID
		0x00, 0x00, // flags: query
		0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // counts
		4, 'h', 'o', 's', 't', 0, // QNAME
		0x00, 0x01, // QTYPE = A
		0x00, 0x01, // QCLASS = IN
	}

	msg, err := llmnr.Decode(packet)
	if err != nil {
		fmt.Println("error:", err)
		return
	}
	fmt.Printf("id=%04x question=%s\n", msg.Header.ID, msg.Questions[0].Name)
	// Output: id=1234 question=host
}

func ExampleFramer() {
	frame := []byte{'h', 'o', 's', 't', 0}
	stream := []byte{0, byte(len(frame))}
	stream = append(stream, frame...)

	framer := llmnr.NewFramer()
	framer.Feed(stream[:4]) // adversarial partial delivery
	if _, err := framer.Next(); err != nil {
		fmt.Println("partial:", err)
	}
	framer.Feed(stream[4:])
	assembled, err := framer.Next()
	if err != nil {
		fmt.Println("error:", err)
		return
	}
	fmt.Printf("frame=%v buffered=%d\n", assembled, framer.Buffered())
	// Output: partial: llmnr: incomplete TCP frame
	// frame=[104 111 115 116 0] buffered=0
}
