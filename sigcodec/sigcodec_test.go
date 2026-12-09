package sigcodec_test

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"net"
	"sync"
	"testing"

	"prescreen.local/ps-05c3ec85e2/sigcodec"
)

const mgcpRequest = "CRCX 1001 aaln/1@gw.example MGCP/1.0\r\n" +
	"C: call-0001\r\n" +
	"L: p:10,40\r\n" +
	"M: sendrecv\r\n"

const mgcpResponse = "200 1001 OK\r\n" +
	"C: call-0001\r\n"

const mgcpWithSDP = "CRCX 1002 aaln/2@gw.example MGCP/1.0\r\n" +
	"CallId: call-0002\r\n" +
	"\r\n" +
	"v=0\r\n" +
	"o=- 123456 1 IN IP4 10.0.0.1\r\n" +
	"s=call\r\n" +
	"c=IN IP4 10.0.0.1\r\n" +
	"t=0 0\r\n" +
	"m=audio 30000 RTP/AVP 8\r\n" +
	"a=rtpmap:8 PCMU/8000\r\n"

const mgcpFinalResponse = "200 2001 Transaction complete\r\n"

const megacoRequest = "MEGACO/1 [10.0.0.1]:2944\r\n" +
	"Transaction = 50001 {\r\n" +
	"  Context = {\r\n" +
	"    Add = ROOT {\r\n" +
	"      Media {\r\n" +
	"        Local {\r\n" +
	"          v=0\r\n" +
	"          m=audio 30000 RTP/AVP 8\r\n" +
	"        }\r\n" +
	"      }\r\n" +
	"    }\r\n" +
	"  }\r\n" +
	"}\r\n"

const megacoReply = "MEGACO/1 [10.0.0.1]:2944\r\n" +
	"Reply = {\r\n" +
	"  Transaction 50002 {\r\n" +
	"    Context = {\r\n" +
	"      Add = ROOT {\r\n" +
	"        Media {\r\n" +
	"          Local {\r\n" +
	"            m=audio 30000 RTP/AVP 8\r\n" +
	"          }\r\n" +
	"        }\r\n" +
	"      }\r\n" +
	"    }\r\n" +
	"  }\r\n" +
	"}\r\n"

const megacoStringBraces = "MEGACO/1 [10.0.0.1]:2944\r\n" +
	"Reply = {\r\n" +
	"  Transaction 50003 {\r\n" +
	"    Context = {\r\n" +
	"      ServiceChange = ROOT {\r\n" +
	"        Services {\r\n" +
	"          Method = Restart, Reason = \"paired } and { inside string\"\r\n" +
	"        }\r\n" +
	"      }\r\n" +
	"    }\r\n" +
	"  }\r\n" +
	"}\r\n"

func sampleFrames() [][]byte {
	return [][]byte{
		[]byte(mgcpRequest),
		[]byte(mgcpResponse),
		[]byte(mgcpWithSDP),
		[]byte(megacoRequest),
		[]byte(megacoReply),
		[]byte(megacoStringBraces),
		[]byte(mgcpFinalResponse),
	}
}

type chunkReader struct {
	data []byte
	pos  int
	size int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	if n > r.size {
		n = r.size
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func decodeAll(t *testing.T, r io.Reader, options ...sigcodec.Option) []*sigcodec.Frame {
	t.Helper()
	decoder := sigcodec.NewDecoder(r, options...)
	var frames []*sigcodec.Frame
	for {
		frame, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return frames
		}
		if err != nil {
			t.Fatalf("Decode failed: %v", err)
		}
		frames = append(frames, frame)
	}
}

func TestStreamChunkEquivalence(t *testing.T) {
	expected := sampleFrames()
	var stream bytes.Buffer
	for _, frame := range expected {
		stream.Write(frame)
	}
	original := stream.Bytes()

	for _, chunkSize := range []int{1, 2, 3, 4, 7, 13, 31, 64, 4096} {
		t.Run(fmt.Sprintf("chunk-%d", chunkSize), func(t *testing.T) {
			decoder := sigcodec.NewDecoder(&chunkReader{data: original, size: chunkSize})
			var rawFrames [][]byte
			for {
				frame, err := decoder.Next()
				if errors.Is(err, io.EOF) {
					break
				}
				if err != nil {
					t.Fatalf("chunk size %d: %v", chunkSize, err)
				}
				rawFrames = append(rawFrames, append([]byte(nil), frame.Raw...))
			}
			if len(rawFrames) != len(expected) {
				t.Fatalf("got %d frames, want %d", len(rawFrames), len(expected))
			}
			for i := range expected {
				if !bytes.Equal(rawFrames[i], expected[i]) {
					t.Fatalf("frame %d byte mismatch for chunk size %d\nwant %q\n got %q", i, chunkSize, expected[i], rawFrames[i])
				}
			}
		})
	}
}

func TestDecoderNetPipeChunked(t *testing.T) {
	expected := sampleFrames()
	var payload bytes.Buffer
	for _, frame := range expected {
		payload.Write(frame)
	}
	raw := payload.Bytes()

	reader, writer := net.Pipe()
	defer reader.Close()
	go func() {
		defer writer.Close()
		for pos := 0; pos < len(raw); {
			chunkSize := 1 + (pos % 37)
			if remaining := len(raw) - pos; chunkSize > remaining {
				chunkSize = remaining
			}
			if _, err := writer.Write(raw[pos : pos+chunkSize]); err != nil {
				return
			}
			pos += chunkSize
		}
	}()

	decoder := sigcodec.NewDecoder(reader)
	var rawFrames [][]byte
	for {
		frame, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatalf("net.Pipe decode: %v", err)
		}
		rawFrames = append(rawFrames, append([]byte(nil), frame.Raw...))
	}

	if len(rawFrames) != len(expected) {
		t.Fatalf("got %d frames, want %d", len(rawFrames), len(expected))
	}
	for i := range expected {
		if !bytes.Equal(rawFrames[i], expected[i]) {
			t.Fatalf("net.Pipe frame %d mismatch", i)
		}
	}
}

func TestDecodedFrameMetadata(t *testing.T) {
	var stream bytes.Buffer
	for _, frame := range sampleFrames() {
		stream.Write(frame)
	}
	frames := decodeAll(t, bytes.NewReader(stream.Bytes()))

	if len(frames) != 7 {
		t.Fatalf("got %d frames", len(frames))
	}

	checks := []struct {
		index        int
		protocol     sigcodec.Protocol
		direction    sigcodec.Direction
		transaction  uint32
		command      string
		code         int
		parameterLen int
		bodyPrefix   string
	}{
		{0, sigcodec.ProtocolMGCP, sigcodec.DirectionRequest, 1001, "CRCX", 0, 3, ""},
		{1, sigcodec.ProtocolMGCP, sigcodec.DirectionResponse, 1001, "", 200, 1, ""},
		{2, sigcodec.ProtocolMGCP, sigcodec.DirectionRequest, 1002, "CRCX", 0, 1, "v=0\r\n"},
		{3, sigcodec.ProtocolMegaco, sigcodec.DirectionRequest, 50001, "Transaction", 0, 0, ""},
		{4, sigcodec.ProtocolMegaco, sigcodec.DirectionResponse, 50002, "Reply", 0, 0, ""},
		{5, sigcodec.ProtocolMegaco, sigcodec.DirectionResponse, 50003, "Reply", 0, 0, ""},
		{6, sigcodec.ProtocolMGCP, sigcodec.DirectionResponse, 2001, "", 200, 0, ""},
	}

	for _, check := range checks {
		frame := frames[check.index]
		if frame.Protocol != check.protocol {
			t.Errorf("frame %d protocol = %v, want %v", check.index, frame.Protocol, check.protocol)
		}
		if frame.Direction != check.direction {
			t.Errorf("frame %d direction = %v, want %v", check.index, frame.Direction, check.direction)
		}
		if frame.TransactionID != check.transaction || !frame.HasTransactionID {
			t.Errorf("frame %d transaction = %d,%v want %d", check.index, frame.TransactionID, frame.HasTransactionID, check.transaction)
		}
		if frame.Command != check.command {
			t.Errorf("frame %d command = %q, want %q", check.index, frame.Command, check.command)
		}
		if frame.Code != check.code {
			t.Errorf("frame %d code = %d, want %d", check.index, frame.Code, check.code)
		}
		if len(frame.Parameters) != check.parameterLen {
			t.Errorf("frame %d parameters = %d, want %d: %+v", check.index, len(frame.Parameters), check.parameterLen, frame.Parameters)
		}
		if check.bodyPrefix != "" && !bytes.HasPrefix(frame.Body, []byte(check.bodyPrefix)) {
			t.Errorf("frame %d body = %q, want prefix %q", check.index, frame.Body, check.bodyPrefix)
		}
	}

	if frames[0].Endpoint != "aaln/1@gw.example" || frames[0].Version != "MGCP/1.0" {
		t.Fatalf("unexpected MGCP request fields: %+v", frames[0])
	}
	if frames[1].Reason != "OK" {
		t.Fatalf("response reason = %q", frames[1].Reason)
	}
	if got := frames[2].Parameters[0]; got.Name != "CallId" || got.Value != "call-0002" || got.Line != 2 {
		t.Fatalf("unexpected CallId parameter: %+v", got)
	}
	if ids := frames[4].TransactionIDs(); len(ids) != 1 || ids[0] != 50002 {
		t.Fatalf("Megaco reply IDs = %v", ids)
	}
}

func TestTransactionIDUint32Boundary(t *testing.T) {
	validMGCP := []byte("CRCX 4294967295 aaln/1@gw MGCP/1.0\r\nC: x\r\n")
	frame, err := sigcodec.ParseFrame(validMGCP)
	if err != nil {
		t.Fatalf("uint32 max should be accepted: %v", err)
	}
	if frame.TransactionID != 4294967295 {
		t.Fatalf("ID = %d", frame.TransactionID)
	}

	overflowMGCP := []byte("200 4294967296 too-large\r\n")
	if _, err := sigcodec.ParseFrame(overflowMGCP); !errors.Is(err, sigcodec.ErrInvalidTransactionID) {
		t.Fatalf("MGCP overflow error = %v, want ErrInvalidTransactionID", err)
	}

	overflowMegaco := []byte("MEGACO/1 [10.0.0.1]:2944\r\n" +
		"Transaction = 4294967296 {\r\n" +
		"  Context = {}\r\n" +
		"}\r\n")
	if _, err := sigcodec.ParseFrame(overflowMegaco); !errors.Is(err, sigcodec.ErrInvalidTransactionID) {
		t.Fatalf("Megaco overflow error = %v, want ErrInvalidTransactionID", err)
	}

	hugeMGCP := []byte("CRCX 18446744073709551616 aaln/1@gw MGCP/1.0\r\n")
	if _, err := sigcodec.ParseFrame(hugeMGCP); !errors.Is(err, sigcodec.ErrInvalidTransactionID) {
		t.Fatalf("uint64 overflow error = %v", err)
	}
}

func TestMissingColonAndMalformedBraces(t *testing.T) {
	missingColon := []byte("CRCX 1001 aaln/1@gw MGCP/1.0\r\n" +
		"CallId call-0001\r\n")
	_, err := sigcodec.ParseFrame(missingColon)
	if !errors.Is(err, sigcodec.ErrMissingColon) {
		t.Fatalf("missing colon error = %v", err)
	}
	var decodeErr *sigcodec.DecodeError
	if !errors.As(err, &decodeErr) || decodeErr.Line != 2 {
		t.Fatalf("expected line-2 DecodeError, got %#v", err)
	}

	unbalanced := []byte("MEGACO/1 [10.0.0.1]:2944\r\n" +
		"Reply = {\r\n" +
		"  Transaction 50001 {\r\n" +
		"    Context = {\r\n" +
		"      Add = ROOT {\r\n" +
		"        Media {\r\n" +
		"        }\r\n" +
		"      }\r\n" +
		"    }\r\n")
	_, err = sigcodec.ParseFrame(unbalanced)
	if !errors.Is(err, sigcodec.ErrUnbalancedBraces) {
		t.Fatalf("unbalanced braces error = %v", err)
	}

	extraClose := []byte("MEGACO/1\r\nTransaction = {\r\n}\r\n}\r\n")
	_, err = sigcodec.ParseFrame(extraClose)
	if !errors.Is(err, sigcodec.ErrUnbalancedBraces) {
		t.Fatalf("extra closing brace error = %v", err)
	}
}

func TestDecoderConsumesInvalidFrameAndContinues(t *testing.T) {
	invalid := "CRCX 1001 aaln/1@gw MGCP/1.0\r\nCallId call\r\n"
	valid := "200 1001 OK\r\n"
	decoder := sigcodec.NewDecoder(bytes.NewReader([]byte(invalid + valid)))

	_, err := decoder.Next()
	if !errors.Is(err, sigcodec.ErrMissingColon) {
		t.Fatalf("first Next error = %v", err)
	}
	frame, err := decoder.Next()
	if err != nil {
		t.Fatalf("second Next should continue: %v", err)
	}
	if frame.Protocol != sigcodec.ProtocolMGCP || frame.Code != 200 || frame.TransactionID != 1001 {
		t.Fatalf("unexpected recovery frame: %+v", frame)
	}
	_, err = decoder.Next()
	if !errors.Is(err, io.EOF) {
		t.Fatalf("final Next error = %v, want EOF", err)
	}
}

func TestMaxMessageSizeIsEnforced(t *testing.T) {
	if sigcodec.DefaultMaxMessageSize != 4*1024*1024 {
		t.Fatalf("DefaultMaxMessageSize = %d", sigcodec.DefaultMaxMessageSize)
	}

	t.Run("custom small limit", func(t *testing.T) {
		payload := append([]byte("CRCX 1001 aaln/1@gw MGCP/1.0\r\n"), bytes.Repeat([]byte("P"), 4096)...)
		decoder := sigcodec.NewDecoder(bytes.NewReader(payload), sigcodec.WithMaxMessageSize(512))
		_, err := decoder.Next()
		if !errors.Is(err, sigcodec.ErrMessageTooLarge) {
			t.Fatalf("error = %v, want ErrMessageTooLarge", err)
		}
		if decoder.Buffered() > 512 {
			t.Fatalf("buffered %d bytes exceeds configured limit", decoder.Buffered())
		}
	})

	t.Run("default four mebibytes", func(t *testing.T) {
		payload := append([]byte("CRCX 1001 aaln/1@gw MGCP/1.0\r\n"), bytes.Repeat([]byte("P"), 5*1024*1024)...)
		decoder := sigcodec.NewDecoder(bytes.NewReader(payload))
		_, err := decoder.Next()
		if !errors.Is(err, sigcodec.ErrMessageTooLarge) {
			t.Fatalf("error = %v, want ErrMessageTooLarge", err)
		}
		if decoder.Buffered() > sigcodec.DefaultMaxMessageSize {
			t.Fatalf("buffered %d bytes exceeds 4 MiB", decoder.Buffered())
		}
	})
}

func TestEncodeFrameRoundTripAndBuilder(t *testing.T) {
	original := sampleFrames()[0]
	frame, err := sigcodec.ParseFrame(original)
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := sigcodec.EncodeFrame(frame)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(encoded, original) {
		t.Fatalf("parsed frame encoding changed exact bytes\nwant %q\n got %q", original, encoded)
	}

	built := sigcodec.NewMGCPRequest("RQNT", 77, "aln/9@gw").
		AddParameter("N", "open").
		AddParameter("X-Test", "yes")
	encoded, err = sigcodec.EncodeMGCP(built)
	if err != nil {
		t.Fatal(err)
	}
	expected := "RQNT 77 aln/9@gw MGCP/1.0\r\n" +
		"N: open\r\n" +
		"X-Test: yes\r\n"
	if string(encoded) != expected {
		t.Fatalf("built encoding =\n%q\nwant\n%q", encoded, expected)
	}
	decoded, err := sigcodec.ParseFrame(encoded)
	if err != nil {
		t.Fatal(err)
	}
	if decoded.Command != "RQNT" || decoded.TransactionID != 77 || len(decoded.Parameters) != 2 {
		t.Fatalf("round trip failed: %+v", decoded)
	}

	var writer bytes.Buffer
	encoder := sigcodec.NewEncoder(&writer)
	if err := encoder.WriteFrame(frame); err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(writer.Bytes(), original) {
		t.Fatal("Encoder.WriteFrame did not preserve Raw")
	}
}

func TestConcurrentDecodersAndParsers(t *testing.T) {
	stream := bytes.Join(sampleFrames(), nil)
	const goroutines = 16
	const iterations = 25
	var wg sync.WaitGroup
	errCh := make(chan error, goroutines*iterations)

	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				decoder := sigcodec.NewDecoder(bytes.NewReader(stream))
				count := 0
				for {
					frame, err := decoder.Next()
					if errors.Is(err, io.EOF) {
						break
					}
					if err != nil {
						errCh <- err
						return
					}
					if frame == nil || len(frame.Raw) == 0 {
						errCh <- errors.New("empty frame")
						return
					}
					count++
				}
				if count != len(sampleFrames()) {
					errCh <- fmt.Errorf("count = %d, want %d", count, len(sampleFrames()))
					return
				}

				for _, raw := range sampleFrames() {
					if _, err := sigcodec.ParseFrame(raw); err != nil {
						errCh <- err
						return
					}
				}
			}
		}()
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}
}
