package frame_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"net"
	"testing"

	"prescreen.local/ps-12cf95698b/opcua/frame"
)

func randomBytes(rng *rand.Rand, max int) []byte {
	n := rng.Intn(max + 1)
	b := make([]byte, n)
	_, _ = rng.Read(b)
	return b
}

// generateMixedStream builds n valid frames of all six kinds with deterministic
// random bodies and returns the structured frames plus their exact wire bytes.
func generateMixedStream(t *testing.T, seed int64, n int) ([]frame.Frame, [][]byte) {
	t.Helper()
	rng := rand.New(rand.NewSource(seed))
	frames := make([]frame.Frame, 0, n)
	wires := make([][]byte, 0, n)
	add := func(f frame.Frame) {
		wires = append(wires, mustEncode(t, f, testLimits))
		frames = append(frames, f)
	}

	for i := 0; i < n; i++ {
		chID := uint32(1 + rng.Intn(256))
		seq := frame.SequenceHeader{SequenceNumber: uint32(i + 1), RequestID: uint32(1 + rng.Intn(1024))}
		switch i % 6 {
		case 0:
			add(frame.NewHello(frame.HelloBody{
				ProtocolVersion:   0,
				ReceiveBufferSize: 8192 + uint32(rng.Intn(60000)),
				SendBufferSize:    8192 + uint32(rng.Intn(60000)),
				MaxMessageSize:    uint32(rng.Intn(1 << 20)),
				MaxChunkCount:     uint32(rng.Intn(128)),
				EndpointURL:       fmt.Sprintf("opc.tcp://192.168.%d.%d:%d/line/%d", rng.Intn(256), rng.Intn(256), 40000+rng.Intn(999), rng.Intn(16)),
			}))
		case 1:
			add(frame.NewAck(frame.AckBody{
				ProtocolVersion:   0,
				ReceiveBufferSize: 65536,
				SendBufferSize:    65536,
				MaxMessageSize:    uint32(rng.Intn(1 << 20)),
				MaxChunkCount:     uint32(rng.Intn(128)),
			}))
		case 2:
			add(frame.NewError(frame.ErrorBody{
				ProtocolVersion: 0,
				Code:            uint32(0x80000000 + rng.Intn(0x00FFFFFF)),
				Reason:          "reason-" + fmt.Sprintf("%d", rng.Intn(100000)),
			}))
		case 3:
			add(frame.NewDataChunk(chID, seq, uint32(rng.Intn(10)), rng.Intn(2) == 0, randomBytes(rng, 512)))
		case 4:
			add(frame.NewOpenChannel(0, seq, frame.AsymmetricSecurityHeader{
				SecurityPolicyURI:             "http://opcfoundation.org/UA/SecurityPolicy#None",
				SenderCertificate:             randomBytes(rng, 256),
				ReceiverCertificateThumbprint: randomBytes(rng, 32),
			}, randomBytes(rng, 128)))
		case 5:
			add(frame.NewCloseChannel(chID, seq, uint32(rng.Intn(10)), randomBytes(rng, 64)))
		}
	}
	return frames, wires
}

func concatWires(wires [][]byte) []byte {
	var stream bytes.Buffer
	for _, w := range wires {
		stream.Write(w)
	}
	return stream.Bytes()
}

// assertStreamRoundTrip drains rd and checks every decoded frame re-encodes
// byte-identically to the original wire frame in order.
func assertStreamRoundTrip(t *testing.T, rd *frame.Reader, wires [][]byte) {
	t.Helper()
	for i, wantWire := range wires {
		got, err := rd.Next()
		if err != nil {
			t.Fatalf("frame %d: Next failed: %v", i, err)
		}
		reEncoded, err := frame.AppendFrame(nil, got, testLimits)
		if err != nil {
			t.Fatalf("frame %d (%s/%c): re-encode failed: %v", i, got.MessageType, got.ChunkType, err)
		}
		if !bytes.Equal(reEncoded, wantWire) {
			t.Fatalf("frame %d (%s/%c): round-trip bytes differ (want %d bytes, got %d)",
				i, got.MessageType, got.ChunkType, len(wantWire), len(reEncoded))
		}
	}
	if _, err := rd.Next(); !errors.Is(err, io.EOF) {
		t.Fatalf("expected clean EOF after %d frames, got %v", len(wires), err)
	}
}

func TestStreamingRandomSlicingRoundTrip(t *testing.T) {
	_, wires := generateMixedStream(t, 20261209, 120)
	stream := concatWires(wires)

	sliceCases := []struct {
		name string
		min  int
		max  int
	}{
		{"one-byte", 1, 1},
		{"tiny-1-3", 1, 3},
		{"small-1-16", 1, 16},
		{"medium-7-64", 7, 64},
		{"wide-1-4096", 1, 4096},
	}
	for _, sc := range sliceCases {
		t.Run(sc.name, func(t *testing.T) {
			for seed := int64(1); seed <= 25; seed++ {
				rd := frame.NewReader(newRandSliceReader(stream, seed*7919+int64(sc.max), sc.min, sc.max), testLimits)
				assertStreamRoundTrip(t, rd, wires)
			}
		})
	}

	t.Run("explicit one byte reader", func(t *testing.T) {
		rd := frame.NewReader(&oneByteReader{data: stream}, testLimits)
		assertStreamRoundTrip(t, rd, wires)
	})
}

func TestStreamingManySeedsProperty(t *testing.T) {
	for seed := int64(1000); seed < 1040; seed++ {
		_, wires := generateMixedStream(t, seed, 40)
		stream := concatWires(wires)
		rd := frame.NewReader(newRandSliceReader(stream, seed, 1, 37), testLimits)
		assertStreamRoundTrip(t, rd, wires)
	}
}

func TestReaderRejectsOversizeUnderSlicing(t *testing.T) {
	f := frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 1}, 0, true, make([]byte, 4096))
	wire := mustEncode(t, f, testLimits)
	lim := frame.DefaultLimits().WithFrameCap(256)
	rd := frame.NewReader(newRandSliceReader(wire, 42, 1, 5), lim)
	_, err := rd.Next()
	if !errors.Is(err, frame.ErrMessageSizeTooLarge) {
		t.Fatalf("want ErrMessageSizeTooLarge, got %v", err)
	}
}

func TestReaderRejectsIllegalComboInStream(t *testing.T) {
	good := mustEncode(t, frame.NewAck(frame.AckBody{}), testLimits)
	bad := rawFrame("HEL", 'C', make([]byte, 20))
	stream := append(append([]byte{}, good...), bad...)
	rd := frame.NewReader(bytes.NewReader(stream), testLimits)
	if _, err := rd.Next(); err != nil {
		t.Fatalf("first ACK should parse: %v", err)
	}
	_, err := rd.Next()
	if !errors.Is(err, frame.ErrIllegalCombination) {
		t.Fatalf("want ErrIllegalCombination from stream, got %v", err)
	}
}

func TestReaderTruncation(t *testing.T) {
	wire := mustEncode(t, frame.NewAck(frame.AckBody{
		ReceiveBufferSize: 8192, SendBufferSize: 8192,
	}), testLimits) // 28 bytes

	for cut := 0; cut <= len(wire); cut++ {
		rd := frame.NewReader(&truncReader{data: wire, limit: cut}, testLimits)
		_, err := rd.Next()
		switch {
		case cut == 0:
			if !errors.Is(err, io.EOF) {
				t.Fatalf("cut=0: want io.EOF, got %v", err)
			}
		case cut < frame.HeaderSize:
			if !errors.Is(err, io.ErrUnexpectedEOF) {
				t.Fatalf("cut=%d: want io.ErrUnexpectedEOF, got %v", cut, err)
			}
		case cut < len(wire):
			if !errors.Is(err, frame.ErrTruncatedFrame) {
				t.Fatalf("cut=%d: want ErrTruncatedFrame, got %v", cut, err)
			}
		default:
			if err != nil {
				t.Fatalf("cut=%d full frame should parse, got %v", cut, err)
			}
		}
	}
}

func TestReadAllEmpty(t *testing.T) {
	frames, err := frame.ReadAll(bytes.NewReader(nil), testLimits)
	if err != nil || len(frames) != 0 {
		t.Fatalf("empty stream: frames=%d err=%v", len(frames), err)
	}
}

// TestReaderOverTCPRandomWrites exercises the real net.Conn path: a server
// pushes the mixed frame stream in random-sized Write calls over loopback and
// the client side uses the streaming Reader exactly as a proxy would.
func TestReaderOverTCPRandomWrites(t *testing.T) {
	_, wires := generateMixedStream(t, 31337, 60)
	stream := concatWires(wires)

	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Skipf("loopback TCP not available in this sandbox: %v", err)
	}
	defer ln.Close()

	serverDone := make(chan struct{})
	go func() {
		defer close(serverDone)
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		rng := rand.New(rand.NewSource(555))
		for pos := 0; pos < len(stream); {
			n := 1 + rng.Intn(257)
			if remaining := len(stream) - pos; n > remaining {
				n = remaining
			}
			if _, err := conn.Write(stream[pos : pos+n]); err != nil {
				return
			}
			pos += n
		}
	}()

	conn, err := net.Dial("tcp", ln.Addr().String())
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()

	rd := frame.NewReader(conn, testLimits)
	assertStreamRoundTrip(t, rd, wires)
	<-serverDone
}
