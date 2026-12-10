package ouch_test

import (
	"fmt"

	"prescreen.local/ps-145dccd366/ouch"
)

func ExampleDecoder_streaming() {
	order := &ouch.EnterOrder{
		UserRefNum:     7,
		Side:           byte(ouch.SideBuy),
		Quantity:       500,
		Symbol:         [8]byte{'A', 'A', 'P', 'L'},
		Price:          1872500,
		TimeInForce:    '0',
		Display:        'Y',
		Capacity:       'A',
		ISOEligibility: 'N',
		ExtBlock: ouch.ExtBlock{Extensions: []ouch.Extension{
			{Tag: ouch.TagMinQty, Value: []byte{0, 0, 0, 10}},
		}},
	}
	wire, err := ouch.MarshalMessage(ouch.PacketSequencedData, order)
	if err != nil {
		panic(err)
	}

	dec, err := ouch.NewDecoder(ouch.WithDirection(ouch.DirInbound))
	if err != nil {
		panic(err)
	}

	// 模拟网络层分两次到达（半包 + 粘连）。
	dec.Feed(wire[:5], func(e ouch.Event) {
		fmt.Println("first feed events:", e.Kind)
	})
	dec.Feed(wire[5:], func(e ouch.Event) {
		if e.Kind != ouch.KindMessage {
			return
		}
		got := e.Message.(*ouch.EnterOrder)
		fmt.Printf("ref=%d qty=%d price=%d\n", got.UserRefNum, got.Quantity, got.Price)
		if v, ok := got.GetExtension(ouch.TagMinQty); ok {
			fmt.Printf("minqty=%d\n", uint32(v[0])<<24|uint32(v[1])<<16|uint32(v[2])<<8|uint32(v[3]))
		}
	})
	// Output:
	// ref=7 qty=500 price=1872500
	// minqty=10
}

func ExampleMarshalFrame_heartbeat() {
	frame, err := ouch.AppendHeartbeat(nil)
	if err != nil {
		panic(err)
	}
	fmt.Printf("% x\n", frame)
	// Output: 00 01 48
}
