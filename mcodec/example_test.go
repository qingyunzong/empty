package mcodec_test

import (
	"errors"
	"fmt"

	"prescreen.local/ps-54f8ba875e/mcodec"
)

func ExampleDecoder_incrementalBinary() {
	// A binary GETQ frame arriving over TCP in arbitrary fragments.
	wire := []byte{
		0x80, 0x09, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		'f', 'o', 'o',
	}
	d := mcodec.NewDecoder(mcodec.Config{MaxFrameSize: 1 << 20})

	chunks := [][]byte{wire[:4], wire[4:19], wire[19:]}
	for _, chunk := range chunks {
		if _, err := d.Feed(chunk); err != nil {
			panic(err)
		}
		for {
			frame, err := d.Next()
			if errors.Is(err, mcodec.ErrNeedMoreData) {
				break
			}
			if err != nil {
				panic(err)
			}
			b := frame.Binary
			info, _ := mcodec.LookupOpcode(b.Opcode)
			fmt.Printf("%s key=%s quiet=%v\n", info.Name, b.Key, info.Quiet)
		}
	}
	if err := d.Finish(); err != nil {
		panic(err)
	}
	// Output: GETQ key=foo quiet=true
}

func ExampleDecoder_incrementalMeta() {
	wire := []byte("ms cache:key 5 C9 O2 q\r\nhello\r\n")
	d := mcodec.NewDecoder(mcodec.Config{})

	for pos := 0; pos < len(wire); {
		n := 7
		if n > len(wire)-pos {
			n = len(wire) - pos
		}
		if _, err := d.Feed(wire[pos : pos+n]); err != nil {
			panic(err)
		}
		pos += n
		for {
			frame, err := d.Next()
			if errors.Is(err, mcodec.ErrNeedMoreData) {
				break
			}
			if err != nil {
				panic(err)
			}
			m := frame.Meta
			datlen, _ := m.Datlen()
			fmt.Printf("%s key=%s datlen=%d value=%q flags=%d\n",
				m.Command, m.Key, datlen, m.Value, len(m.Flags))
		}
	}
	// Output: ms key=cache:key datlen=5 value="hello" flags=3
}

func ExampleEncodeBinary() {
	frame := &mcodec.BinaryFrame{
		Kind: mcodec.KindResponse, Opcode: mcodec.OpGet, Status: mcodec.StatusNoErr,
		Opaque: 7, Key: []byte("k"), Value: []byte("v"),
	}
	wire, err := mcodec.EncodeBinary(frame, 1<<20)
	if err != nil {
		panic(err)
	}
	fmt.Printf("bytes=%d magic=0x%02x\n", len(wire), wire[0])
	// Output: bytes=26 magic=0x81
}
