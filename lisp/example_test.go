package lisp_test

import (
	"bytes"
	"fmt"
	"log"

	"prescreen.local/ps-527aba45da/lisp"
)

func ExampleDecodeFrame() {
	reply := &lisp.MapReply{
		Nonce: 0x1234,
		Records: []lisp.MapRecord{{
			TTL:           1440,
			LocatorCount:  1,
			MaskLen:       24,
			Authoritative: true,
			EIDAFI:        lisp.AFIIPv4,
			EID:           []byte{192, 0, 2, 0},
			Locators: []lisp.Locator{{
				R: true, Priority: 1, Weight: 100,
				AFI: lisp.AFIIPv4, Addr: []byte{203, 0, 113, 1},
			}},
		}},
	}
	wire, err := lisp.Marshal(reply)
	if err != nil {
		log.Fatal(err)
	}
	msg, err := lisp.DecodeFrame(wire)
	if err != nil {
		log.Fatal(err)
	}
	decoded := msg.(*lisp.MapReply)
	fmt.Println(decoded.Records[0].EIDAFI, decoded.Records[0].MaskLen)
	// Output: 1 24
}

func ExampleDecoder() {
	wire, err := lisp.Marshal(&lisp.MapReply{Nonce: 7})
	if err != nil {
		log.Fatal(err)
	}

	// A bounded decoder; the default ceiling is 4 MiB per pending frame.
	d := lisp.NewDecoder(&lisp.Config{MaxFrameBytes: 1 << 16})

	// Feed the stream one byte at a time; framing is discovered incrementally.
	for _, b := range wire {
		if _, err := d.Write([]byte{b}); err != nil {
			log.Fatal(err)
		}
	}
	for {
		msg, err := d.Next()
		if err != nil {
			log.Fatal(err)
		}
		if msg == nil {
			break
		}
		fmt.Println(lisp.MessageTypeOf(msg))
	}
	if err := d.Close(); err != nil {
		log.Fatal(err)
	}
	// Output: Map-Reply
}

func ExampleDecodeStream() {
	first, _ := lisp.Marshal(&lisp.MapReply{Nonce: 1})
	second, _ := lisp.Marshal(&lisp.MapNotify{Nonce: 2})
	stream := bytes.NewReader(append(first, second...))

	err := lisp.DecodeStream(stream, nil, func(m lisp.Message) error {
		fmt.Println(lisp.MessageTypeOf(m))
		return nil
	})
	if err != nil {
		log.Fatal(err)
	}
	// Output:
	// Map-Reply
	// Map-Notify
}

func ExampleFrameError() {
	// Type nibble 15 is unassigned.
	_, err := lisp.DecodeFrame([]byte{0xf0, 0, 0, 0})
	if fe, ok := err.(*lisp.FrameError); ok {
		fmt.Println(fe.Kind)
	}
	// Output: unknown message type
}
