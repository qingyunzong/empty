package tplcodec_test

import (
	"encoding/binary"
	"fmt"

	"prescreen.local/ps-f31adaf2ed/tplcodec"
)

type tradeVisitor struct {
	tplcodec.NoopVisitor
	price  uint64
	side   int64
	symbol string
}

func (v *tradeVisitor) OnField(f tplcodec.FieldSpec, data []byte) {
	switch f.Name {
	case "price":
		val, _ := tplcodec.UintScalar(f, data)
		v.price = val
	case "side":
		val, _ := tplcodec.IntScalar(f, data)
		v.side = val
	}
}

func (v *tradeVisitor) OnVarField(_ tplcodec.VarFieldSpec, data []byte) {
	v.symbol = string(data)
}

// ExampleDecoder shows streaming a fragmented binary frame through the
// allocation-free decoder.
func ExampleDecoder() {
	schema := tplcodec.NewSchema(42)
	tpl := tplcodec.Template{
		ID:          7,
		Name:        "Trade",
		BlockLength: 9,
		Fields: []tplcodec.FieldSpec{
			{ID: 1, Name: "price", Offset: 0, Type: tplcodec.TypeU64},
			{ID: 2, Name: "side", Offset: 8, Type: tplcodec.TypeI8},
		},
		VarFields: []tplcodec.VarFieldSpec{{ID: 3, Name: "symbol"}},
	}
	if err := schema.Register(tpl); err != nil {
		panic(err)
	}

	body := make([]byte, 0, 16)
	var tmp [8]byte
	binary.LittleEndian.PutUint64(tmp[:], 195_25)
	body = append(body, tmp[:]...)
	body = append(body, 1)                   // side = +1
	body = append(body, 3, 0, 'E', 'S', 'Z') // uint16 length then bytes
	frame := make([]byte, tplcodec.FrameHeaderSize+len(body))
	frame[0], frame[1] = tplcodec.Preamble0, tplcodec.Preamble1
	binary.LittleEndian.PutUint32(frame[2:], uint32(len(frame)))
	binary.LittleEndian.PutUint16(frame[6:], 7)  // template id
	binary.LittleEndian.PutUint16(frame[8:], 42) // schema id
	copy(frame[14:], body)

	visitor := &tradeVisitor{}
	d := tplcodec.NewDecoder(schema, visitor)

	// First transport shard carries only the header; Next keeps waiting.
	if _, err := d.Write(frame[:tplcodec.FrameHeaderSize]); err != nil {
		panic(err)
	}
	headerOnly := d.Next()
	if _, err := d.Write(frame[tplcodec.FrameHeaderSize:]); err != nil {
		panic(err)
	}
	decoded := d.Next()
	fmt.Println("header only:", headerOnly)
	fmt.Printf("price=%d side=%d symbol=%q complete: %v error: %v\n",
		visitor.price, visitor.side, visitor.symbol, decoded, d.Err())

	// Output:
	// header only: false
	// price=19525 side=1 symbol="ESZ" complete: true error: <nil>
}
