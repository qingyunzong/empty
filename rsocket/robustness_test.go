package rsocket

import (
	"bytes"
	"math/rand"
	"testing"
)

func TestRandomByteStreamsNeverPanic(t *testing.T) {
	rng := rand.New(rand.NewSource(0x5253_4f43))
	for iteration := 0; iteration < 1000; iteration++ {
		length := rng.Intn(320)
		wire := make([]byte, length)
		for i := range wire {
			wire[i] = byte(rng.Intn(256))
		}

		func() {
			defer func() {
				if recovered := recover(); recovered != nil {
					t.Fatalf("random stream iteration %d panicked: %v", iteration, recovered)
				}
			}()

			_, _ = DecodeFrame(wire)

			whole := NewDecoder(DefaultConfig())
			_, _ = whole.Feed(wire)
			_ = whole.Finish()

			byteDecoder := NewDecoder(DefaultConfig())
			for i := range wire {
				_, _ = byteDecoder.Feed(wire[i : i+1])
			}
			_ = byteDecoder.Finish()

			session := NewSession(Config{
				MaxMemory:           4096,
				MaxFrameLength:      1024,
				MaxReassembledBytes: 1024,
				MaxFragments:        8,
			})
			_, _, _ = session.Feed(wire)
			_ = session.Finish()
			_ = session.MemoryBytes()
		}()
	}
}

func TestReadFrameWriteToAndAppendTCP(t *testing.T) {
	frame := sampleFrames()[4]
	wire := mustEncodeTCP(t, frame)

	decoded, err := ReadFrame(bytes.NewReader(wire))
	if err != nil {
		t.Fatalf("ReadFrame: %v", err)
	}
	if decoded.Type != frame.Type || decoded.StreamID != frame.StreamID {
		t.Fatalf("ReadFrame identity = %s/%d", decoded.Type, decoded.StreamID)
	}

	var writer bytes.Buffer
	written, err := frame.WriteTo(&writer)
	if err != nil {
		t.Fatalf("WriteTo: %v", err)
	}
	if int(written) != len(wire) || !bytes.Equal(writer.Bytes(), wire) {
		t.Fatalf("WriteTo bytes = %d/%x, want %d/%x", written, writer.Bytes(), len(wire), wire)
	}

	appended, err := frame.AppendTCP(nil)
	if err != nil {
		t.Fatalf("AppendTCP: %v", err)
	}
	if !bytes.Equal(appended, wire) {
		t.Fatal("AppendTCP output differs from EncodeTCP")
	}

	decoder := NewDecoder(DefaultConfig())
	if err := decoder.Err(); err != nil {
		t.Fatalf("fresh decoder error = %v", err)
	}
	decoder.Reset()
}
