package hessian_test

import (
	"fmt"

	"prescreen.local/ps-a0519c5226/hessian"
)

func ExampleMarshal() {
	data, err := hessian.Marshal([]any{int64(1), "two", true, 3.5})
	if err != nil {
		panic(err)
	}
	v, err := hessian.Unmarshal(data)
	if err != nil {
		panic(err)
	}
	fmt.Println(v.([]any)[1])
	// Output: two
}

func ExampleConfig_cycles() {
	// A self-referential list is rejected by default.
	selfish := []byte{
		hessian.TagListFixDirect + 1, // fixed untyped list, length 1 (ref 0)
		hessian.TagRef, 0x90,         // reference slot 0 -> itself
	}
	if _, err := hessian.Unmarshal(selfish); err != hessian.ErrCircularGraph {
		panic("expected cycle rejection")
	}

	// Opting in preserves the cyclic graph without infinite recursion.
	cfg := hessian.Config{AllowCycles: true}
	v, err := hessian.NewDecoderWithConfig(selfish, cfg).Decode()
	if err != nil {
		panic(err)
	}
	list := v.([]any)
	fmt.Println(len(list))
	// Output: 1
}
