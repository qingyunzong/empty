package frame_test

import (
	"bytes"
	"context"
	"errors"
	"strings"
	"testing"
	"time"

	"prescreen.local/ps-12cf95698b/opcua/frame"
)

func chunkFrame(typ frame.MessageType, c frame.ChunkType, chID, seq, req uint32, token uint32, payload []byte, abort *frame.AbortBody) frame.Frame {
	f := frame.Frame{
		MessageType:     typ,
		ChunkType:       c,
		SecureChannelID: chID,
		SequenceNumber:  seq,
		RequestID:       req,
		SecurityTokenID: token,
		Payload:         payload,
		Abort:           abort,
	}
	return f
}

func TestAssemblerMultiChunkHappyPath(t *testing.T) {
	a := frame.NewAssembler(testLimits, 42)

	if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 42, 10, 7, 1001, []byte("hello "), nil)); err != nil {
		t.Fatal(err)
	}
	if !a.Pending() {
		t.Fatal("expected assembly pending after C")
	}
	if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 42, 11, 7, 1001, []byte("world"), nil)); err != nil {
		t.Fatal(err)
	}
	msg, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 42, 12, 7, 1001, []byte("!"), nil))
	if err != nil {
		t.Fatal(err)
	}
	if msg == nil {
		t.Fatal("expected completed message")
	}
	if msg.ChannelID != 42 || msg.RequestID != 7 || msg.SequenceNumber != 12 || msg.ChunkCount != 3 {
		t.Fatalf("unexpected message metadata: %+v", msg)
	}
	if string(msg.Payload) != "hello world!" {
		t.Fatalf("payload mismatch: %q", msg.Payload)
	}
	if a.Pending() {
		t.Fatal("assembler should be idle after F")
	}

	// A following single F starts a fresh message with the next sequence.
	msg2, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 42, 13, 8, 1001, []byte("next"), nil))
	if err != nil {
		t.Fatal(err)
	}
	if string(msg2.Payload) != "next" || msg2.ChunkCount != 1 || msg2.RequestID != 8 {
		t.Fatalf("second message mismatch: %+v", msg2)
	}
}

func TestAssemblerSequenceDisorderRejected(t *testing.T) {
	t.Run("gap before final", func(t *testing.T) {
		a := frame.NewAssembler(testLimits, 0)
		if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 1, 1, 1, 0, []byte("a"), nil)); err != nil {
			t.Fatal(err)
		}
		// Expected seq 2; final arrives with seq 3 (missing chunk 2).
		_, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 1, 3, 1, 0, []byte("b"), nil))
		var se *frame.SequenceError
		if !errors.As(err, &se) || !errors.Is(err, frame.ErrSequenceDisorder) {
			t.Fatalf("want *SequenceError/ErrSequenceDisorder, got %v", err)
		}
		if se.Expected != 2 || se.Got != 3 {
			t.Fatalf("sequence fields wrong: %+v", se)
		}
	})

	t.Run("disordered abort does not block", func(t *testing.T) {
		a := frame.NewAssembler(testLimits, 0)
		if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 1, 5, 9, 0, []byte("partial"), nil)); err != nil {
			t.Fatal(err)
		}
		// Abort frame carries seq 7 while 6 is missing. A blocking reassembler
		// would wait forever; Feed returns immediately with a sequence error.
		done := make(chan error, 1)
		go func() {
			_, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkAbort, 1, 7, 9, 0, nil,
				&frame.AbortBody{Code: 1, Reason: "abort"}))
			done <- err
		}()
		select {
		case err := <-done:
			if !errors.Is(err, frame.ErrSequenceDisorder) {
				t.Fatalf("want sequence disorder, got %v", err)
			}
		case <-time.After(2 * time.Second):
			t.Fatal("Feed blocked on disordered abort (channel would stall)")
		}
	})

	t.Run("duplicate sequence", func(t *testing.T) {
		a := frame.NewAssembler(testLimits, 0)
		f := chunkFrame(frame.TypeMessage, frame.ChunkFinal, 1, 100, 1, 0, []byte("x"), nil)
		if _, err := a.Feed(f); err != nil {
			t.Fatal(err)
		}
		_, err := a.Feed(f)
		if !errors.Is(err, frame.ErrSequenceDisorder) {
			t.Fatalf("duplicate seq should be rejected, got %v", err)
		}
	})

	t.Run("uint32 wrap", func(t *testing.T) {
		a := frame.NewAssembler(testLimits, 0)
		if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 1, 0xFFFFFFFF, 1, 0, []byte("a"), nil)); err != nil {
			t.Fatal(err)
		}
		msg, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 1, 0, 2, 0, []byte("b"), nil))
		if err != nil {
			t.Fatalf("wrap from MaxUint32 to 0 must be accepted: %v", err)
		}
		if string(msg.Payload) != "b" {
			t.Fatalf("wrap message payload wrong: %q", msg.Payload)
		}
	})

	t.Run("opn and clo participate in sequence space", func(t *testing.T) {
		a := frame.NewAssembler(testLimits, 0)
		if _, err := a.Feed(frame.NewOpenChannel(0, frame.SequenceHeader{SequenceNumber: 1},
			frame.AsymmetricSecurityHeader{SecurityPolicyURI: "p"}, nil)); err != nil {
			t.Fatal(err)
		}
		if _, err := a.Feed(frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 2, RequestID: 1}, 0, true, []byte("svc"))); err != nil {
			t.Fatal(err)
		}
		if _, err := a.Feed(frame.NewCloseChannel(1, frame.SequenceHeader{SequenceNumber: 3}, 0, nil)); err != nil {
			t.Fatal(err)
		}
		_, err := a.Feed(frame.NewCloseChannel(1, frame.SequenceHeader{SequenceNumber: 9}, 0, nil))
		if !errors.Is(err, frame.ErrSequenceDisorder) {
			t.Fatalf("CLO seq gap should be rejected, got %v", err)
		}
	})
}

func TestAssemblerAbortResets(t *testing.T) {
	a := frame.NewAssembler(testLimits, 7)
	if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 7, 1, 3, 0, []byte("partial-1"), nil)); err != nil {
		t.Fatal(err)
	}
	_, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkAbort, 7, 2, 3, 0, nil,
		&frame.AbortBody{Code: 0x80830000, Reason: "Bad_TcpMessageTooLarge"}))
	var ab *frame.AbortError
	if !errors.As(err, &ab) || !errors.Is(err, frame.ErrAborted) {
		t.Fatalf("want *AbortError, got %v", err)
	}
	if ab.Code != 0x80830000 || ab.Reason != "Bad_TcpMessageTooLarge" || ab.SequenceNumber != 2 {
		t.Fatalf("abort fields wrong: %+v", ab)
	}
	if a.Pending() {
		t.Fatal("abort must reset assembly")
	}
	// A new message on the next sequence works.
	msg, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 7, 3, 4, 0, []byte("fresh"), nil))
	if err != nil {
		t.Fatalf("post-abort message failed: %v", err)
	}
	if string(msg.Payload) != "fresh" {
		t.Fatalf("post-abort payload wrong: %q", msg.Payload)
	}
}

func TestAssemblerRequestIDAndChannel(t *testing.T) {
	a := frame.NewAssembler(testLimits, 42)
	if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 42, 1, 11, 0, []byte("a"), nil)); err != nil {
		t.Fatal(err)
	}
	_, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 42, 2, 12, 0, []byte("b"), nil))
	if !errors.Is(err, frame.ErrRequestIDMismatch) {
		t.Fatalf("want ErrRequestIDMismatch, got %v", err)
	}

	_, err = a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 99, 3, 11, 0, []byte("c"), nil))
	if !errors.Is(err, frame.ErrChannelMismatch) {
		t.Fatalf("want ErrChannelMismatch, got %v", err)
	}

	// Control frames are not fed to the assembler.
	_, err = a.Feed(frame.NewAck(frame.AckBody{}))
	if !errors.Is(err, frame.ErrNotSecureFrame) {
		t.Fatalf("want ErrNotSecureFrame, got %v", err)
	}
}

func TestAssemblerLimits(t *testing.T) {
	t.Run("chunk count", func(t *testing.T) {
		lim := frame.DefaultLimits()
		lim.MaxChunkCount = 2
		a := frame.NewAssembler(lim, 0)
		if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 1, 1, 1, 0, []byte("a"), nil)); err != nil {
			t.Fatal(err)
		}
		if _, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkIntermediate, 1, 2, 1, 0, []byte("b"), nil)); err != nil {
			t.Fatalf("second chunk within limit: %v", err)
		}
		_, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 1, 3, 1, 0, []byte("c"), nil))
		if !errors.Is(err, frame.ErrChunkLimit) {
			t.Fatalf("want ErrChunkLimit, got %v", err)
		}
	})

	t.Run("message size", func(t *testing.T) {
		lim := frame.DefaultLimits()
		lim.MaxMessageSize = 8
		a := frame.NewAssembler(lim, 0)
		_, err := a.Feed(chunkFrame(frame.TypeMessage, frame.ChunkFinal, 1, 1, 1, 0, make([]byte, 16), nil))
		if !errors.Is(err, frame.ErrMessageTooLarge) {
			t.Fatalf("want ErrMessageTooLarge, got %v", err)
		}
	})
}

func TestSessionRandomSlicedPipeline(t *testing.T) {
	// Build a stream: HEL, ACK, OPN, a 3-chunk MSG, a final MSG, CLO.
	var wires [][]byte
	add := func(f frame.Frame) { wires = append(wires, mustEncode(t, f, testLimits)) }
	add(frame.NewHello(frame.HelloBody{ReceiveBufferSize: 8192, SendBufferSize: 8192, EndpointURL: "opc.tcp://proxy:4840"}))
	add(frame.NewAck(frame.AckBody{ReceiveBufferSize: 8192, SendBufferSize: 8192}))
	add(frame.NewOpenChannel(0, frame.SequenceHeader{SequenceNumber: 1, RequestID: 1},
		frame.AsymmetricSecurityHeader{SecurityPolicyURI: "http://opcfoundation.org/UA/SecurityPolicy#None"}, nil))
	add(frame.NewDataChunk(7, frame.SequenceHeader{SequenceNumber: 2, RequestID: 100}, 0, false, []byte("chunk-1-")))
	add(frame.NewDataChunk(7, frame.SequenceHeader{SequenceNumber: 3, RequestID: 100}, 0, false, []byte("chunk-2-")))
	add(frame.NewDataChunk(7, frame.SequenceHeader{SequenceNumber: 4, RequestID: 100}, 0, true, []byte("chunk-3")))
	add(frame.NewDataChunk(7, frame.SequenceHeader{SequenceNumber: 5, RequestID: 101}, 0, true, []byte("single")))
	add(frame.NewCloseChannel(7, frame.SequenceHeader{SequenceNumber: 6, RequestID: 102}, 0, nil))

	stream := concatWires(wires)
	sess := frame.NewSession(newRandSliceReader(stream, 99, 1, 11), testLimits, 0)
	var controls, opens, closes, messages, aborts int
	var assembled []byte
	err := sess.Run(context.Background(), func(ev frame.Event) error {
		switch ev.Kind {
		case frame.EventControl:
			controls++
		case frame.EventOpenChannel:
			opens++
		case frame.EventCloseChannel:
			closes++
		case frame.EventMessage:
			messages++
			assembled = append(assembled, ev.Message.Payload...)
		case frame.EventAbort:
			aborts++
		}
		return nil
	})
	if err != nil {
		t.Fatalf("session run: %v", err)
	}
	if controls != 2 || opens != 1 || closes != 1 || messages != 2 || aborts != 0 {
		t.Fatalf("event counts: control=%d open=%d close=%d msg=%d abort=%d", controls, opens, closes, messages, aborts)
	}
	if string(assembled) != "chunk-1-chunk-2-chunk-3single" {
		t.Fatalf("assembled payload mismatch: %q", assembled)
	}
}

func TestSessionDisorderReturnsErrorAndNeverBlocks(t *testing.T) {
	// Stream where the final chunk of a multi-chunk message skips a sequence.
	var stream bytes.Buffer
	stream.Write(mustEncode(t, frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 1, RequestID: 1}, 0, false, []byte("a")), testLimits))
	stream.Write(mustEncode(t, frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 3, RequestID: 1}, 0, true, []byte("b")), testLimits))

	sess := frame.NewSession(bytes.NewReader(stream.Bytes()), testLimits, 0)
	done := make(chan error, 1)
	go func() { done <- sess.Run(context.Background(), func(frame.Event) error { return nil }) }()
	select {
	case err := <-done:
		if !errors.Is(err, frame.ErrSequenceDisorder) {
			t.Fatalf("want sequence disorder from session, got %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("session blocked on disordered final chunk")
	}
}

func TestSessionAbortEventContinues(t *testing.T) {
	var stream bytes.Buffer
	stream.Write(mustEncode(t, frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 1, RequestID: 1}, 0, false, []byte("partial")), testLimits))
	stream.Write(mustEncode(t, frame.NewAbort(1, frame.SequenceHeader{SequenceNumber: 2, RequestID: 1}, 0, 5, "boom"), testLimits))
	stream.Write(mustEncode(t, frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 3, RequestID: 2}, 0, true, []byte("recovered")), testLimits))

	sess := frame.NewSession(bytes.NewReader(stream.Bytes()), testLimits, 0)
	var abort *frame.AbortError
	var messages int
	err := sess.Run(context.Background(), func(ev frame.Event) error {
		switch ev.Kind {
		case frame.EventAbort:
			abort = ev.Abort
		case frame.EventMessage:
			messages++
			if string(ev.Message.Payload) != "recovered" {
				t.Errorf("post-abort payload: %q", ev.Message.Payload)
			}
		}
		return nil
	})
	if err != nil {
		t.Fatalf("run: %v", err)
	}
	if abort == nil || abort.Code != 5 || abort.Reason != "boom" {
		t.Fatalf("abort event missing/wrong: %+v", abort)
	}
	if messages != 1 {
		t.Fatalf("expected one recovered message, got %d", messages)
	}
}

func TestSessionContextCancel(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	sess := frame.NewSession(bytes.NewReader([]byte("whatever")), testLimits, 0)
	err := sess.Run(ctx, func(frame.Event) error { return nil })
	if !errors.Is(err, context.Canceled) {
		t.Fatalf("want context.Canceled, got %v", err)
	}
}

func TestNegotiationLimitsAndValidation(t *testing.T) {
	h := frame.HelloBody{
		ProtocolVersion: 0, ReceiveBufferSize: 65536, SendBufferSize: 65536,
		MaxMessageSize: 1 << 20, MaxChunkCount: 0, EndpointURL: "opc.tcp://x",
	}
	a := frame.AckBody{
		ProtocolVersion: 0, ReceiveBufferSize: 65536, SendBufferSize: 65536,
		MaxMessageSize: 1 << 20, MaxChunkCount: 0,
	}

	srv := frame.NewNegotiation(frame.RoleServer)
	srv.ApplyHello(h)
	srv.ApplyAck(a)
	if got := srv.InboundFrameLimit(); got != 65536 {
		t.Fatalf("server inbound cap = %d, want 65536", got)
	}
	if issues := srv.Validate(); len(issues) != 0 {
		t.Fatalf("expected no issues for symmetric negotiation, got %+v", issues)
	}
	lim := srv.ApplyToLimits(frame.DefaultLimits())
	if lim.MaxFrameSize != 65536 {
		t.Fatalf("limits not applied: %+v", lim)
	}

	// A frame larger than the negotiated cap is rejected by a Reader using it.
	big := mustEncode(t, frame.NewDataChunk(1, frame.SequenceHeader{SequenceNumber: 1}, 0, true, make([]byte, 70000)), frame.DefaultLimits())
	rd := frame.NewReader(bytes.NewReader(big), lim)
	if _, err := rd.Next(); !errors.Is(err, frame.ErrMessageSizeTooLarge) {
		t.Fatalf("negotiated cap not enforced: %v", err)
	}

	cli := frame.NewNegotiation(frame.RoleClient)
	cli.ApplyHello(h)
	cli.ApplyAck(a)
	if got := cli.InboundFrameLimit(); got != 65536 {
		t.Fatalf("client inbound cap = %d, want 65536", got)
	}

	// Inconsistent negotiation produces validation errors.
	badAck := a
	badAck.ReceiveBufferSize = 70000 // > HEL.SendBuffer 65536
	badAck.ProtocolVersion = 1
	bad := frame.NewNegotiation(frame.RoleServer)
	bad.ApplyHello(h)
	bad.ApplyAck(badAck)
	var codes []string
	for _, is := range bad.Validate() {
		codes = append(codes, is.Code)
	}
	if !contains(codes, "ack-recv-exceeds-hello-send") || !contains(codes, "ack-version-too-high") {
		t.Fatalf("expected consistency issues, got %v", codes)
	}

	// ECC-sized buffers only produce warnings, not errors.
	ecc := frame.HelloBody{ReceiveBufferSize: 1024, SendBufferSize: 1024}
	eccAck := frame.AckBody{ReceiveBufferSize: 1024, SendBufferSize: 1024}
	eccNeg := frame.NewNegotiation(frame.RoleServer)
	eccNeg.ApplyHello(ecc)
	eccNeg.ApplyAck(eccAck)
	var warn bool
	for _, is := range eccNeg.Validate() {
		if is.Severity == "warning" && strings.Contains(is.Code, "below-rsa-min") {
			warn = true
		}
	}
	if !warn {
		t.Fatal("expected RSA-minimum warning for 1024-byte buffers")
	}
}

func contains(s []string, want string) bool {
	for _, v := range s {
		if v == want {
			return true
		}
	}
	return false
}
