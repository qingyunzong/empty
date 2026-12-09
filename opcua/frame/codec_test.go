package frame_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"strings"
	"testing"

	"prescreen.local/ps-12cf95698b/opcua/frame"
)

func TestACKKnownWireBytes(t *testing.T) {
	// ACK with protocol version 0 and 65536/65536 buffers, zero limits.
	f := frame.NewAck(frame.AckBody{
		ProtocolVersion:   0,
		ReceiveBufferSize: 65536,
		SendBufferSize:    65536,
		MaxMessageSize:    0,
		MaxChunkCount:     0,
	})
	wire := mustEncode(t, f, testLimits)

	want := []byte{
		'A', 'C', 'K', 'F', 28, 0, 0, 0,
		0, 0, 0, 0,
		0, 0, 1, 0, // 65536 LE
		0, 0, 1, 0,
		0, 0, 0, 0,
		0, 0, 0, 0,
	}
	if !bytes.Equal(wire, want) {
		t.Fatalf("ACK wire mismatch:\n got % x\nwant % x", wire, want)
	}

	got := mustDecode(t, wire, testLimits)
	if got.MessageType != frame.TypeAcknowledge || got.ChunkType != frame.ChunkFinal || got.MessageSize == 0 {
		t.Fatalf("bad header parse: %+v", got)
	}
	if got.Ack == nil || *got.Ack != *f.Ack {
		t.Fatalf("ACK body mismatch: %+v", got.Ack)
	}
}

func TestControlFramesRoundTrip(t *testing.T) {
	cases := []struct {
		name string
		f    frame.Frame
	}{
		{"hello-empty-url", frame.NewHello(frame.HelloBody{
			ProtocolVersion: 0, ReceiveBufferSize: 8192, SendBufferSize: 8192,
			MaxMessageSize: 1 << 20, MaxChunkCount: 32, EndpointURL: "",
		})},
		{"hello-url", frame.NewHello(frame.HelloBody{
			ProtocolVersion: 0, ReceiveBufferSize: 65536, SendBufferSize: 65536,
			MaxMessageSize: 0, MaxChunkCount: 0,
			EndpointURL: "opc.tcp://10.0.0.1:4840/proxy/channel",
		})},
		{"hello-unicode-url", frame.NewHello(frame.HelloBody{
			ProtocolVersion: 0, ReceiveBufferSize: 16384, SendBufferSize: 16384,
			EndpointURL: "opc.tcp://代理.example:4840/工业互联网",
		})},
		{"ack", frame.NewAck(frame.AckBody{
			ProtocolVersion: 0, ReceiveBufferSize: 65536, SendBufferSize: 65536,
			MaxMessageSize: 4 << 20, MaxChunkCount: 64,
		})},
		{"err-empty-reason", frame.NewError(frame.ErrorBody{Code: 0x80050000})},
		{"err-reason", frame.NewError(frame.ErrorBody{
			ProtocolVersion: 0, Code: 0x80830000, Reason: "Bad_TcpMessageTooLarge",
		})},
		{"err-max-reason", frame.NewError(frame.ErrorBody{Code: 0x80010000, Reason: strings.Repeat("x", 4096)})},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			wire := mustEncode(t, tc.f, testLimits)
			got := mustDecode(t, wire, testLimits)
			reEncoded := mustEncode(t, got, testLimits)
			if !bytes.Equal(reEncoded, wire) {
				t.Fatalf("re-encode differs from original wire\n orig % x\n reenc % x", wire, reEncoded)
			}
		})
	}
}

func TestSecureFramesRoundTrip(t *testing.T) {
	payload := bytes.Repeat([]byte{0xAA, 0x00, 0x11, 0xFF}, 64)
	opn := frame.NewOpenChannel(0, frame.SequenceHeader{SequenceNumber: 1, RequestID: 1},
		frame.AsymmetricSecurityHeader{
			SecurityPolicyURI:             "http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256",
			SenderCertificate:             bytes.Repeat([]byte{0x30}, 256),
			ReceiverCertificateThumbprint: []byte{0x01, 0x02, 0x03, 0x04},
		}, payload)
	opnNone := frame.NewOpenChannel(0, frame.SequenceHeader{SequenceNumber: 1, RequestID: 1},
		frame.AsymmetricSecurityHeader{
			SecurityPolicyURI:             "http://opcfoundation.org/UA/SecurityPolicy#None",
			SenderCertificate:             nil, // null ByteString
			ReceiverCertificateThumbprint: nil,
		}, nil)
	msgSingle := frame.NewDataChunk(42, frame.SequenceHeader{SequenceNumber: 2, RequestID: 7}, 1001, true, payload)
	msgChunk := frame.NewDataChunk(42, frame.SequenceHeader{SequenceNumber: 3, RequestID: 7}, 1001, false, []byte("part-1-"))
	clo := frame.NewCloseChannel(42, frame.SequenceHeader{SequenceNumber: 9, RequestID: 9}, 1001, nil)
	abort := frame.NewAbort(42, frame.SequenceHeader{SequenceNumber: 8, RequestID: 7}, 1001, 0x80830000, "chunk too large")

	for _, tc := range []struct {
		name string
		f    frame.Frame
	}{
		{"opn-asym", opn},
		{"opn-none-null-certs", opnNone},
		{"msg-final", msgSingle},
		{"msg-intermediate", msgChunk},
		{"clo", clo},
		{"msg-abort", abort},
	} {
		t.Run(tc.name, func(t *testing.T) {
			wire := mustEncode(t, tc.f, testLimits)
			got := mustDecode(t, wire, testLimits)
			if got.MessageType != tc.f.MessageType || got.ChunkType != tc.f.ChunkType {
				t.Fatalf("type/chunk mismatch: got %s/%c want %s/%c",
					got.MessageType, got.ChunkType, tc.f.MessageType, tc.f.ChunkType)
			}
			if got.SecureChannelID != tc.f.SecureChannelID ||
				got.SequenceNumber != tc.f.SequenceNumber || got.RequestID != tc.f.RequestID {
				t.Fatalf("sequence header mismatch: %+v", got)
			}
			reEncoded := mustEncode(t, got, testLimits)
			if !bytes.Equal(reEncoded, wire) {
				t.Fatalf("re-encode mismatch\n orig len=%d reenc len=%d", len(wire), len(reEncoded))
			}
		})
	}

	ab := mustDecode(t, mustEncode(t, abort, testLimits), testLimits)
	if ab.Abort == nil || ab.Abort.Code != 0x80830000 || ab.Abort.Reason != "chunk too large" {
		t.Fatalf("abort body not parsed: %+v", ab.Abort)
	}
	if !bytes.Equal(ab.Payload, nil) {
		t.Fatalf("abort payload should be empty, got %d bytes", len(ab.Payload))
	}
}

func TestTypeChunkMatrix(t *testing.T) {
	// Legal combinations must decode (with bodies built to satisfy bounds).
	legal := map[string]map[byte][]byte{
		"HEL": {'F': mustEncode(t, frame.NewHello(frame.HelloBody{EndpointURL: "opc.tcp://x"}), testLimits)[8:]},
		"ACK": {'F': mustEncode(t, frame.NewAck(frame.AckBody{}), testLimits)[8:]},
		"ERR": {'F': mustEncode(t, frame.NewError(frame.ErrorBody{}), testLimits)[8:]},
		"OPN": {'F': mustEncode(t, frame.NewOpenChannel(1, frame.SequenceHeader{},
			frame.AsymmetricSecurityHeader{SecurityPolicyURI: "p"}, nil), testLimits)[8:]},
		"CLO": {'F': mustEncode(t, frame.NewCloseChannel(1, frame.SequenceHeader{}, 0, nil), testLimits)[8:]},
		"MSG": {
			'C': mustEncode(t, frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 1}, 0, false, []byte("x")), testLimits)[8:],
			'F': mustEncode(t, frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 1}, 0, true, []byte("x")), testLimits)[8:],
			'A': mustEncode(t, frame.NewAbort(1, frame.SequenceHeader{SequenceNumber: 1}, 0, 1, "r"), testLimits)[8:],
		},
	}
	for typ, chunks := range legal {
		for chunk, body := range chunks {
			b := rawFrame(typ, chunk, body)
			if _, _, err := frame.DecodeFrame(b, testLimits); err != nil {
				t.Errorf("legal combo %s/%c rejected: %v", typ, chunk, err)
			}
		}
	}

	// Illegal combinations: every non-F flag on the single-frame types and
	// unknown flag values on MSG.
	illegal := []struct {
		typ   string
		chunk byte
	}{
		{"HEL", 'C'}, {"HEL", 'A'}, {"HEL", 'X'},
		{"ACK", 'C'}, {"ACK", 'A'}, {"ACK", '0'},
		{"ERR", 'C'}, {"ERR", 'A'},
		{"OPN", 'C'}, {"OPN", 'A'},
		{"CLO", 'C'}, {"CLO", 'A'},
		{"MSG", 'X'}, {"MSG", '0'}, {"MSG", '\x00'},
		{"RHE", 'F'}, // unsupported type in this implementation
		{"XYZ", 'F'},
		{"hel", 'F'}, // case sensitive
	}
	for _, tc := range illegal {
		b := rawFrame(tc.typ, tc.chunk, []byte{0, 0, 0, 0})
		_, _, err := frame.DecodeFrame(b, testLimits)
		if err == nil {
			t.Errorf("illegal combo %s/%c accepted", tc.typ, tc.chunk)
			continue
		}
		switch {
		case tc.typ == "RHE" || tc.typ == "XYZ" || tc.typ == "hel":
			if !errors.Is(err, frame.ErrUnknownMessageType) {
				t.Errorf("%s/%c: want ErrUnknownMessageType, got %v", tc.typ, tc.chunk, err)
			}
		case tc.chunk != 'C' && tc.chunk != 'F' && tc.chunk != 'A':
			if !errors.Is(err, frame.ErrBadChunkType) {
				t.Errorf("%s/%c: want ErrBadChunkType, got %v", tc.typ, tc.chunk, err)
			}
		default:
			if !errors.Is(err, frame.ErrIllegalCombination) {
				t.Errorf("%s/%c: want ErrIllegalCombination, got %v", tc.typ, tc.chunk, err)
			}
		}
	}

	// Encoder must refuse illegal pairs too.
	bad := frame.Frame{MessageType: frame.TypeHello, ChunkType: frame.ChunkIntermediate, Hello: &frame.HelloBody{}}
	if _, err := frame.AppendFrame(nil, bad, testLimits); !errors.Is(err, frame.ErrIllegalCombination) {
		t.Fatalf("encoder accepted HEL/C: %v", err)
	}
}

func TestMessageSizeBounds(t *testing.T) {
	// Declared size below the 8-byte header.
	for _, size := range []uint32{0, 1, 7} {
		b := make([]byte, 8)
		copy(b[0:3], "ACK")
		b[3] = 'F'
		binary.LittleEndian.PutUint32(b[4:8], size)
		_, _, err := frame.DecodeFrame(b, testLimits)
		if !errors.Is(err, frame.ErrMessageSizeTooSmall) {
			t.Errorf("size=%d: want ErrMessageSizeTooSmall, got %v", size, err)
		}
		var se *frame.SizeError
		if !errors.As(err, &se) || se.Size != size {
			t.Errorf("size=%d: want *SizeError with Size=%d", size, size)
		}
	}

	// Size within header minimum but below the ACK body minimum (28).
	b := rawFrame("ACK", 'F', make([]byte, 4)) // total 12
	_, _, err := frame.DecodeFrame(b, testLimits)
	if !errors.Is(err, frame.ErrBodyTooShort) {
		t.Fatalf("ACK short body: want ErrBodyTooShort, got %v", err)
	}

	// Declared size exceeds the negotiated per-frame cap.
	smallCap := frame.DefaultLimits().WithFrameCap(64)
	f := frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 1}, 0, true, make([]byte, 128))
	wire := mustEncode(t, f, frame.DefaultLimits()) // encodes fine under default
	_, _, err = frame.DecodeFrame(wire, smallCap)
	if !errors.Is(err, frame.ErrMessageSizeTooLarge) {
		t.Fatalf("oversize frame: want ErrMessageSizeTooLarge, got %v", err)
	}
	if _, err := frame.AppendFrame(nil, f, smallCap); !errors.Is(err, frame.ErrMessageSizeTooLarge) {
		t.Fatalf("encoder over cap: want ErrMessageSizeTooLarge, got %v", err)
	}

	// Buffer shorter than declared size -> truncated signal for stream reader.
	full := rawFrame("ACK", 'F', make([]byte, 20)) // 28 bytes total
	_, _, err = frame.DecodeFrame(full[:20], testLimits)
	if !errors.Is(err, frame.ErrTruncatedFrame) {
		t.Fatalf("partial buffer: want ErrTruncatedFrame, got %v", err)
	}
	_, _, err = frame.DecodeFrame(full[:4], testLimits)
	if !errors.Is(err, frame.ErrShortHeader) {
		t.Fatalf("sub-header buffer: want ErrShortHeader, got %v", err)
	}
}

func TestLengthPrefixBoundaries(t *testing.T) {
	t.Run("endpoint url overruns frame", func(t *testing.T) {
		body := make([]byte, 24)                         // 5 u32
		binary.LittleEndian.PutUint32(body[20:24], 1000) // claims 1000 URL bytes
		b := rawFrame("HEL", 'F', body)
		_, _, err := frame.DecodeFrame(b, testLimits)
		if !errors.Is(err, frame.ErrLengthPrefix) {
			t.Fatalf("want ErrLengthPrefix, got %v", err)
		}
		var le *frame.LengthError
		if !errors.As(err, &le) {
			t.Fatalf("want *LengthError, got %T", err)
		}
	})

	t.Run("negative length other than -1", func(t *testing.T) {
		body := make([]byte, 24)
		binary.LittleEndian.PutUint32(body[20:24], 0xFFFFFFFE) // Int32 -2
		b := rawFrame("HEL", 'F', body)
		_, _, err := frame.DecodeFrame(b, testLimits)
		if !errors.Is(err, frame.ErrLengthPrefix) {
			t.Fatalf("want ErrLengthPrefix, got %v", err)
		}
	})

	t.Run("url over configured cap", func(t *testing.T) {
		lim := frame.DefaultLimits()
		lim.MaxEndpointURLLength = 16
		url := strings.Repeat("u", 32)
		b := mustEncode(t, frame.NewHello(frame.HelloBody{EndpointURL: url}), frame.DefaultLimits())
		_, _, err := frame.DecodeFrame(b, lim)
		if !errors.Is(err, frame.ErrLengthPrefix) {
			t.Fatalf("want ErrLengthPrefix for cap, got %v", err)
		}
	})

	t.Run("reason over spec 4096", func(t *testing.T) {
		encodeLim := frame.DefaultLimits()
		encodeLim.MaxReasonLength = 1 << 20
		b := mustEncode(t, frame.NewError(frame.ErrorBody{Reason: strings.Repeat("r", 4097)}), encodeLim)
		_, _, err := frame.DecodeFrame(b, testLimits)
		if !errors.Is(err, frame.ErrLengthPrefix) {
			t.Fatalf("want ErrLengthPrefix for reason, got %v", err)
		}
	})

	t.Run("opn certificate length overrun", func(t *testing.T) {
		// Hand-craft OPN prefix + policy URI (empty) + cert length huge.
		var body bytes.Buffer
		body.Write(make([]byte, 16))                          // channel + seq + req
		body.Write([]byte{0, 0, 0, 0})                        // policy uri len 0
		binary.Write(&body, binary.LittleEndian, int32(9999)) // sender cert length
		b := rawFrame("OPN", 'F', body.Bytes())
		_, _, err := frame.DecodeFrame(b, testLimits)
		if !errors.Is(err, frame.ErrLengthPrefix) {
			t.Fatalf("want ErrLengthPrefix, got %v", err)
		}
	})

	t.Run("trailing bytes rejected", func(t *testing.T) {
		// Craft an ACK whose declared MessageSize includes two extra body bytes
		// beyond the exactly specified 20-byte ACK body.
		extra := rawFrame("ACK", 'F', append(make([]byte, 20), 0x01)) // size 29
		_, _, err := frame.DecodeFrame(extra, testLimits)
		if !errors.Is(err, frame.ErrTrailingBytes) {
			t.Fatalf("want ErrTrailingBytes, got %v", err)
		}
	})

	t.Run("null url prefix accepted", func(t *testing.T) {
		body := make([]byte, 24)
		binary.LittleEndian.PutUint32(body[20:24], 0xFFFFFFFF) // -1 null
		b := rawFrame("HEL", 'F', body)                        // total size 32 = minHELSize
		f, n, err := frame.DecodeFrame(b, testLimits)
		if err != nil {
			t.Fatalf("null HEL url should parse: %v", err)
		}
		if n != 32 || f.Hello.EndpointURL != "" {
			t.Fatalf("unexpected parse: n=%d url=%q", n, f.Hello.EndpointURL)
		}
	})
}

func TestCodecSharedConcurrentShape(t *testing.T) {
	// Basic stateless sharing sanity (heavy concurrency lives in concurrency_test).
	c := frame.NewCodec(testLimits)
	f := frame.NewAck(frame.AckBody{ReceiveBufferSize: 8192, SendBufferSize: 8192})
	b, err := c.Append(nil, f)
	if err != nil {
		t.Fatal(err)
	}
	got, n, err := c.Decode(b)
	if err != nil || n != len(b) {
		t.Fatalf("codec decode failed: %v n=%d", err, n)
	}
	if got.Ack.ReceiveBufferSize != 8192 {
		t.Fatalf("bad round trip: %+v", got.Ack)
	}
}
