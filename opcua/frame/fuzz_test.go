package frame_test

import (
	"testing"

	"prescreen.local/ps-12cf95698b/opcua/frame"
)

// FuzzDecodeFrame feeds arbitrary bytes to the strict decoder. The decoder must
// never panic; it must either return a parsed frame or a classified error.
func FuzzDecodeFrame(f *testing.F) {
	lim := frame.DefaultLimits()

	enc := func(fr frame.Frame) []byte {
		b, err := frame.AppendFrame(nil, fr, lim)
		if err != nil {
			panic(err)
		}
		return b
	}

	seedACK := enc(frame.NewAck(frame.AckBody{
		ReceiveBufferSize: 65536, SendBufferSize: 65536,
	}))
	seedHEL := enc(frame.NewHello(frame.HelloBody{
		EndpointURL: "opc.tcp://127.0.0.1:4840",
	}))
	seedMSG := enc(frame.NewDataChunk(1,
		frame.SequenceHeader{SequenceNumber: 1, RequestID: 1}, 0, true, []byte("service")))
	seedOPN := enc(frame.NewOpenChannel(0,
		frame.SequenceHeader{SequenceNumber: 1, RequestID: 1},
		frame.AsymmetricSecurityHeader{SecurityPolicyURI: "p#None"}, nil))

	f.Add(seedACK)
	f.Add(seedHEL)
	f.Add(seedMSG)
	f.Add(seedOPN)
	f.Add([]byte{0xFF, 0xFF, 0xFF, 'F', 0xFF, 0xFF, 0xFF, 0xFF})

	f.Fuzz(func(t *testing.T, b []byte) {
		// Default strict limits.
		_, _, _ = frame.DecodeFrame(b, lim)
		// Tight negotiated-style limits must also stay panic-free.
		tight := frame.DefaultLimits().WithFrameCap(256)
		_, _, _ = frame.DecodeFrame(b, tight)

		// The streaming reader over a randomly sliced view must never panic.
		rd := frame.NewReader(&oneByteReader{data: b}, lim)
		for i := 0; i < 64; i++ {
			if _, err := rd.Next(); err != nil {
				break
			}
		}
	})
}
