package frame_test

import (
	"bytes"
	"sync"
	"testing"

	"prescreen.local/ps-12cf95698b/opcua/frame"
)

// TestConcurrentCodecReuse runs many goroutines against one shared stateless
// Codec and verifies encode -> decode -> re-encode identity for every frame.
func TestConcurrentCodecReuse(t *testing.T) {
	codec := frame.NewCodec(frame.DefaultLimits())
	const goroutines = 32
	const iterations = 200

	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)

	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				seed := uint32(g*iterations + i)
				var f frame.Frame
				switch i % 6 {
				case 0:
					f = frame.NewHello(frame.HelloBody{
						ReceiveBufferSize: 8192, SendBufferSize: 8192,
						EndpointURL: "opc.tcp://127.0.0.1:4840/proxy",
					})
				case 1:
					f = frame.NewAck(frame.AckBody{ReceiveBufferSize: 65536, SendBufferSize: 65536})
				case 2:
					f = frame.NewError(frame.ErrorBody{Code: 0x80000000 | seed, Reason: "concurrent"})
				case 3:
					payload := bytes.Repeat([]byte{byte(seed), byte(seed >> 8)}, 1+(i%32))
					f = frame.NewDataChunk(seed%97+1, frame.SequenceHeader{SequenceNumber: seed, RequestID: seed},
						seed%8, i%2 == 0, payload)
				case 4:
					f = frame.NewOpenChannel(0, frame.SequenceHeader{SequenceNumber: seed, RequestID: seed},
						frame.AsymmetricSecurityHeader{SecurityPolicyURI: "p#None", SenderCertificate: []byte{byte(seed)},
							ReceiverCertificateThumbprint: nil}, []byte("body"))
				default:
					f = frame.NewCloseChannel(seed%97+1, frame.SequenceHeader{SequenceNumber: seed, RequestID: seed},
						seed%8, nil)
				}

				wire, err := codec.Append(nil, f)
				if err != nil {
					errCh <- err
					return
				}
				got, n, err := codec.Decode(wire)
				if err != nil {
					errCh <- err
					return
				}
				if n != len(wire) {
					errCh <- &countError{msg: "consumed bytes mismatch"}
					return
				}
				reEncoded, err := codec.Append(nil, got)
				if err != nil {
					errCh <- err
					return
				}
				if !bytes.Equal(reEncoded, wire) {
					errCh <- &countError{msg: "round-trip bytes differ under concurrency"}
					return
				}
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}
}

type countError struct{ msg string }

func (e *countError) Error() string { return e.msg }

// TestConcurrentWriterSharedSink verifies the mutex-protected Writer serializes
// frames correctly when many goroutines share one writer and sink.
func TestConcurrentWriterSharedSink(t *testing.T) {
	sink := &frame.SafeBuffer{}
	w := frame.NewWriter(sink, frame.DefaultLimits())
	const goroutines = 24
	const perG = 100

	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < perG; i++ {
				f := frame.NewAck(frame.AckBody{
					ProtocolVersion:   0,
					ReceiveBufferSize: uint32(8192 + g),
					SendBufferSize:    uint32(8192 + i),
				})
				if err := w.WriteFrame(f); err != nil {
					errCh <- err
					return
				}
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}

	frames, err := frame.ReadAll(bytes.NewReader(sink.Bytes()), frame.DefaultLimits())
	if err != nil {
		t.Fatalf("parallel writer output not parseable: %v", err)
	}
	if want := goroutines * perG; len(frames) != want {
		t.Fatalf("parsed %d frames, want %d", len(frames), want)
	}
	for _, f := range frames {
		if f.Ack == nil || f.Ack.ReceiveBufferSize < 8192 || f.Ack.ReceiveBufferSize > 8192+goroutines {
			t.Fatalf("corrupt ACK under concurrent writes: %+v", f.Ack)
		}
	}
}

// TestConcurrentNegotiation exercises the mutex-protected negotiation tracker.
func TestConcurrentNegotiation(t *testing.T) {
	n := frame.NewNegotiation(frame.RoleServer)
	var wg sync.WaitGroup
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			h := frame.HelloBody{ReceiveBufferSize: 65536, SendBufferSize: 65536}
			a := frame.AckBody{ReceiveBufferSize: 65536, SendBufferSize: 65536}
			n.ApplyHello(h)
			n.ApplyAck(a)
			_ = n.InboundFrameLimit()
			_ = n.Validate()
		}()
	}
	wg.Wait()
	if got := n.InboundFrameLimit(); got != 65536 {
		t.Fatalf("negotiation cap = %d", got)
	}
}
