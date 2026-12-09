package nsqcodec_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"

	"prescreen.local/ps-0d9bed342c/nsqcodec"
)

// ExampleDecoder shows the canonical pull-style usage for a Go proxy that
// already has an io.Reader over a TCP connection.
func ExampleDecoder() {
	var wire []byte
	wire = nsqcodec.AppendMagic(wire)

	id := nsqcodec.MessageID{}
	copy(id[:], "0123456789abcdef")
	wire = append(wire, nsqcodec.EncodeFIN(id)...)
	wire = append(wire, nsqcodec.EncodePUB("orders", []byte("order-42"))...)

	dec := nsqcodec.NewCommandDecoder(bytes.NewReader(wire))
	for {
		rec, err := dec.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			fmt.Println("decode error:", err)
			return
		}
		switch rec.Kind {
		case nsqcodec.KindMagic:
			fmt.Println("magic ok")
		case nsqcodec.KindCommand:
			switch rec.Command {
			case nsqcodec.CmdFIN:
				fmt.Printf("FIN %s\n", rec.ID.String())
			case nsqcodec.CmdPUB:
				fmt.Printf("PUB %s %d bytes\n", rec.Topic, len(rec.Body))
			}
		}
	}
	// Output:
	// magic ok
	// FIN 0123456789abcdef
	// PUB orders 8 bytes
}

// ExampleStream shows push-style feeding for proxies that read into their
// own buffers and want to parse without an intervening io.Reader.
func ExampleStream() {
	wire := nsqcodec.EncodeRDY(42)
	stream := nsqcodec.NewStream(nsqcodec.Config{Mode: nsqcodec.ModeClient, SkipMagic: true})

	// Feed in deliberately tiny chunks; the state machine reassembles lines.
	for _, b := range wire {
		stream.Feed([]byte{b})
	}
	rec, err := stream.Decode()
	if err != nil {
		fmt.Println("error:", err)
		return
	}
	fmt.Printf("%s %d\n", rec.Command, rec.RDY)
	// Output: RDY 42
}

// ExampleParseMPUB shows safe nested-container decoding with explicit
// bounds validation.
func ExampleParseMPUB() {
	body, err := nsqcodec.BuildMPUBBody([][]byte{[]byte("one"), []byte("two")})
	if err != nil {
		panic(err)
	}
	count, messages, err := nsqcodec.ParseMPUB(body)
	if err != nil {
		fmt.Println("invalid MPUB:", err)
		return
	}
	fmt.Printf("count=%d first=%s second=%s\n", count, messages[0], messages[1])
	// Output: count=2 first=one second=two
}
