package pgwire_test

import (
	"fmt"

	"prescreen.local/ps-d9395b56b8/pgwire"
)

func ExampleEncoder_EncodeBind() {
	enc := &pgwire.Encoder{}

	raw, err := enc.EncodeBind(pgwire.BindSpec{
		Portal:        "p",
		Statement:     "s",
		ParamFormats:  []uint16{0, 1},
		Params:        [][]byte{nil, {0xde, 0xad}},
		ResultFormats: []uint16{1},
	})
	if err != nil {
		panic(err)
	}

	var s pgwire.Stream
	s.Phase = pgwire.PhaseNormal
	if err := s.Write(raw); err != nil {
		panic(err)
	}
	for s.Scan() {
		if s.Err() != nil {
			panic(s.Err())
		}
		f := s.Frame()
		fmt.Printf("tag=%c kind=%d\n", f.Tag, f.Kind)
		bind, err := pgwire.ParseBind(f.Payload)
		if err != nil {
			panic(err)
		}
		fmt.Printf("portal=%q params=%d nullFirst=%v\n",
			bind.Portal, len(bind.Params), bind.Params[0].Value == nil)
	}
	// Output:
	// tag=B kind=1
	// portal="p" params=2 nullFirst=true
}

func ExampleStream_startup() {
	enc := &pgwire.Encoder{}
	ssl, err := enc.Startup([]byte{0x04, 0xd2, 0x16, 0x2f})
	if err != nil {
		panic(err)
	}

	var s pgwire.Stream
	s.Phase = pgwire.PhaseStartup
	_ = s.Write(ssl)
	for s.Scan() {
		f := s.Frame()
		fmt.Printf("kind=%d code=%d\n", f.Kind, f.StartupCode())
	}
	// Output:
	// kind=2 code=80877103
}
