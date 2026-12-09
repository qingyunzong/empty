package frame_test

import (
	"bytes"
	"context"
	"fmt"

	"prescreen.local/ps-12cf95698b/opcua/frame"
)

// ExampleReader shows the core proxy pattern: encode frames, feed the byte
// stream through a slicing-resistant Reader and validate each frame.
func ExampleReader() {
	limits := frame.DefaultLimits()

	hello := frame.NewHello(frame.HelloBody{
		ProtocolVersion:   0,
		ReceiveBufferSize: 65536,
		SendBufferSize:    65536,
		EndpointURL:       "opc.tcp://proxy.example:4840",
	})
	ack := frame.NewAck(frame.AckBody{
		ProtocolVersion: 0, ReceiveBufferSize: 65536, SendBufferSize: 65536,
	})

	var stream bytes.Buffer
	for _, f := range []frame.Frame{hello, ack} {
		b, err := frame.EncodeFrame(f, limits)
		if err != nil {
			panic(err)
		}
		stream.Write(b)
	}

	rd := frame.NewReader(&oneByteReader{data: stream.Bytes()}, limits)
	for {
		f, err := rd.Next()
		if err != nil {
			break
		}
		fmt.Printf("%s/%c\n", f.MessageType, f.ChunkType)
	}

	// Output:
	// HEL/F
	// ACK/F
}

// ExampleSession demonstrates sequence-checked reassembly of a chunked
// service Message over a randomly sliced stream.
func ExampleSession() {
	limits := frame.DefaultLimits()
	var stream bytes.Buffer
	seq := frame.SequenceHeader{SequenceNumber: 1, RequestID: 42}
	parts := [][]byte{[]byte("OPC UA "), []byte("proxy "), []byte("frame")}
	for i, part := range parts {
		final := i == len(parts)-1
		f := frame.NewDataChunk(7, seq, 100, final, part)
		seq.SequenceNumber++
		b, err := frame.EncodeFrame(f, limits)
		if err != nil {
			panic(err)
		}
		stream.Write(b)
	}

	sess := frame.NewSession(newRandSliceReader(stream.Bytes(), 7, 1, 4), limits, 0)
	err := sess.Run(context.Background(), func(ev frame.Event) error {
		if ev.Kind == frame.EventMessage {
			fmt.Printf("message req=%d chunks=%d payload=%q\n",
				ev.Message.RequestID, ev.Message.ChunkCount, string(ev.Message.Payload))
		}
		return nil
	})
	if err != nil {
		panic(err)
	}

	// Output:
	// message req=42 chunks=3 payload="OPC UA proxy frame"
}

// ExampleNegotiation shows deriving the inbound frame cap from HEL/ACK.
func ExampleNegotiation() {
	neg := frame.NewNegotiation(frame.RoleServer)
	neg.ApplyHello(frame.HelloBody{ReceiveBufferSize: 65536, SendBufferSize: 65536})
	neg.ApplyAck(frame.AckBody{ReceiveBufferSize: 8192, SendBufferSize: 65536})

	limits := neg.ApplyToLimits(frame.DefaultLimits())
	fmt.Printf("max inbound frame = %d\n", limits.MaxFrameSize)

	// Output:
	// max inbound frame = 8192
}
