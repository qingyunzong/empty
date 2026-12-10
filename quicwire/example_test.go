package quicwire_test

import (
	"bytes"
	"fmt"
	"io"

	"prescreen.local/ps-27e8b74387/quicwire"
)

func ExampleAppendVarInt() {
	wire, _ := quicwire.AppendVarInt(nil, 151288)
	fmt.Printf("%x\n", wire)
	v, _, _ := quicwire.ReadVarInt(wire)
	fmt.Println(v)
	// Output:
	// 80024ef8
	// 151288
}

func ExampleParseFrame() {
	wire, _ := quicwire.MarshalFrame(&quicwire.MaxDataFrame{MaximumData: 1048576})
	frame, n, err := quicwire.ParseFrame(wire)
	if err != nil {
		fmt.Println("error:", err)
		return
	}
	fmt.Printf("%T %+v consumed=%d\n", frame, frame, n)
	// Output:
	// *quicwire.MaxDataFrame &{MaximumData:1048576} consumed=5
}

func ExampleStreamReader() {
	packet, _ := quicwire.MarshalFrame(&quicwire.PingFrame{})
	r := quicwire.NewStreamReader(bytes.NewReader(packet))
	for {
		frame, _, err := r.ReadFrame()
		if err == io.EOF {
			break
		}
		if err != nil {
			fmt.Println("error:", err)
			return
		}
		fmt.Printf("%T\n", frame)
	}
	// Output:
	// quicwire.PingFrame
}

func ExampleStreamReader_malformed() {
	// CRYPTO frame advertising offset=2^62-1 plus length=1 overflows.
	offset, _ := quicwire.AppendVarInt(nil, quicwire.MaxVarInt)
	length, _ := quicwire.AppendVarInt(nil, 1)
	hostile := append([]byte{quicwire.TypeCrypto}, offset...)
	hostile = append(hostile, length...)
	hostile = append(hostile, 0x01)
	_, _, err := quicwire.ParseFrame(hostile)
	fmt.Println(err == quicwire.ErrIntegerOverflow)
	// Output:
	// true
}
