package cops

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"sync"
	"testing"
)

func validMessage() Message {
	return Message{
		Header: Header{
			Version:    Version1,
			Flags:      FlagSolicited,
			Opcode:     OpKeepAlive,
			ClientType: 0x1234,
		},
	}
}

func encodeTestMessage(t *testing.T, message Message) []byte {
	t.Helper()
	raw, err := Marshal(message)
	if err != nil {
		t.Fatalf("Marshal() error = %v", err)
	}
	return raw
}

func TestMarshalAndDecodeMessage(t *testing.T) {
	raw := encodeTestMessage(t, validMessage())
	decoder := NewDecoder()
	n, err := decoder.Write(raw)
	if err != nil || n != len(raw) {
		t.Fatalf("Write() = (%d, %v), want (%d, nil)", n, err, len(raw))
	}
	message, err := decoder.Next()
	if err != nil || message == nil {
		t.Fatalf("Next() = (%v, %v)", message, err)
	}
	if message.Header.Version != Version1 || message.Header.Flags != FlagSolicited ||
		message.Header.Opcode != OpKeepAlive || message.Header.ClientType != 0x1234 ||
		message.Header.Length != uint32(headerSize) {
		t.Fatalf("unexpected header: %+v", message.Header)
	}
	if message, err := decoder.Next(); message != nil || err != nil {
		t.Fatalf("second Next() = (%v, %v), want empty", message, err)
	}
}

func TestArbitraryByteSplitsMatchWholePacket(t *testing.T) {
	base := encodeTestMessage(t, validMessage())
	whole, wholeErr := decodeOnce(base)

	for split := 1; split <= len(base); split++ {
		decoder := NewDecoder()
		var got *Message
		var join []byte
		for start := 0; start < len(base); start += split {
			end := start + split
			if end > len(base) {
				end = len(base)
			}
			n, err := decoder.Write(base[start:end])
			if err != nil {
				t.Fatalf("split %d Write(%d:%d) error = %v", split, start, end, err)
			}
			if n != end-start {
				t.Fatalf("split %d consumed %d, want %d", split, n, end-start)
			}
			join = append(join, base[start:end]...)
			message, err := decoder.Next()
			if err != nil {
				t.Fatalf("split %d Next() error = %v", split, err)
			}
			if message != nil {
				got = message
				if end != len(base) {
					t.Fatalf("frame completed early at split %d offset %d", split, end)
				}
			}
		}
		if !equalMessageResult(got, nil, whole, wholeErr) {
			t.Fatalf("split %d result differs from whole-packet decode", split)
		}
		if string(join) != string(base) {
			t.Fatalf("split %d changed input", split)
		}
	}
}

func TestMultipleFramesAndTrailingBytes(t *testing.T) {
	one := encodeTestMessage(t, validMessage())
	stream := append(append([]byte{}, one...), one...)
	stream = append(stream, one[:3]...)

	decoder := NewDecoder()
	n, err := decoder.Write(stream)
	if err != nil {
		t.Fatalf("Write() error = %v", err)
	}
	if n != len(one) {
		t.Fatalf("Write consumed %d, want one frame %d", n, len(one))
	}
	message, err := decoder.Next()
	if err != nil || message == nil {
		t.Fatalf("first frame = (%v, %v)", message, err)
	}

	n, err = decoder.Write(stream[len(one):])
	if err != nil {
		t.Fatalf("Write second frame error = %v", err)
	}
	if n != len(one) {
		t.Fatalf("second Write consumed %d, want %d", n, len(one))
	}
	message, err = decoder.Next()
	if err != nil || message == nil {
		t.Fatalf("second frame = (%v, %v)", message, err)
	}

	n, err = decoder.Write(stream[2*len(one):])
	if err != nil {
		t.Fatalf("Write partial frame error = %v", err)
	}
	if n != 3 {
		t.Fatalf("partial Write consumed %d, want 3", n)
	}
	if message, err := decoder.Next(); message != nil || err != nil {
		t.Fatalf("partial frame Next() = (%v, %v)", message, err)
	}

	n, err = decoder.Write(one[3:])
	if err != nil {
		t.Fatalf("completing partial frame: %v", err)
	}
	if n != len(one)-3 {
		t.Fatalf("completion consumed %d, want %d", n, len(one)-3)
	}
	message, err = decoder.Next()
	if err != nil || message == nil {
		t.Fatalf("completed partial frame = (%v, %v)", message, err)
	}
}

func TestHeaderValidation(t *testing.T) {
	tests := []struct {
		name   string
		mutate func([]byte)
		want   error
	}{
		{"version", func(b []byte) { b[0] = 0x21 }, ErrUnsupportedVersion},
		{"reserved flag", func(b []byte) { b[0] = 0x18 }, ErrReservedFlag},
		{"unknown opcode", func(b []byte) { b[1] = 99 }, ErrUnknownOpcode},
		{"short length", func(b []byte) { putU32(b[4:], 4) }, ErrShortMessageLength},
		{"unaligned length", func(b []byte) { putU32(b[4:], 9) }, ErrUnalignedMessageLength},
		{"too large", func(b []byte) { putU32(b[4:], uint32(MaxFrameSize+4)) }, ErrFrameTooLarge},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			raw := append([]byte(nil), encodeTestMessage(t, validMessage())...)
			test.mutate(raw)
			_, err := decodeOnce(raw)
			if !errors.Is(err, test.want) {
				t.Fatalf("error = %v, want %v", err, test.want)
			}
		})
	}
}

func TestObjectStructuralValidation(t *testing.T) {
	object := Object{CNum: CNumHandle, CType: CTypeDefault, Data: []byte{0, 0, 0, 0}}
	message := Message{Header: Header{Opcode: OpRequest, ClientType: 7}, Objects: []Object{
		object,
		{CNum: CNumContext, CType: CTypeDefault, Data: []byte{0, 0, 0, 0}},
	}}
	raw := encodeTestMessage(t, message)

	tests := []struct {
		name   string
		mutate func([]byte)
		want   error
	}{
		{"short object", func(b []byte) { b[11] = 3 }, ErrInvalidObjectLength},
		{"unaligned object", func(b []byte) { b[11] = 5 }, ErrUnalignedObjectLength},
		{"overflow object", func(b []byte) { b[11] = 252 }, ErrObjectOverflow},
		{"unknown enum", func(b []byte) { binary.BigEndian.PutUint16(b[8:10], 999) }, ErrUnknownObjectType},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			malformed := append([]byte(nil), raw...)
			test.mutate(malformed)
			_, err := decodeOnce(malformed)
			if !errors.Is(err, test.want) {
				t.Fatalf("error = %v, want %v", err, test.want)
			}
		})
	}
}

func TestRequiredAndUnexpectedObjects(t *testing.T) {
	request := Message{Header: Header{Opcode: OpRequest, ClientType: 1}, Objects: []Object{
		{CNum: CNumHandle, CType: CTypeDefault, Data: make([]byte, 4)},
		{CNum: CNumContext, CType: CTypeDefault, Data: make([]byte, 4)},
	}}
	raw := encodeTestMessage(t, request)
	binary.BigEndian.PutUint16(raw[16:18], uint16(CNumClientSI))
	if _, err := decodeOnce(raw); !errors.Is(err, ErrMissingRequiredObject) {
		t.Fatalf("missing object error = %v", err)
	}

	report := Message{Header: Header{Opcode: OpReport, ClientType: 3}, Objects: []Object{
		{CNum: CNumHandle, CType: CTypeDefault, Data: make([]byte, 4)},
		{CNum: CNumReportType, CType: CTypeDefault, Data: make([]byte, 4)},
	}}
	raw, err := Marshal(report)
	if err != nil {
		t.Fatal(err)
	}
	raw[1] = byte(OpKeepAlive)
	if _, err := decodeOnce(raw); !errors.Is(err, ErrUnexpectedObject) {
		t.Fatalf("unexpected object error = %v", err)
	}
}

func TestDuplicateObjectRejected(t *testing.T) {
	message := Message{Header: Header{Opcode: OpRequest, ClientType: 1}, Objects: []Object{
		{CNum: CNumHandle, CType: CTypeDefault, Data: make([]byte, 4)},
		{CNum: CNumHandle, CType: CTypeDefault, Data: make([]byte, 4)},
		{CNum: CNumContext, CType: CTypeDefault, Data: make([]byte, 4)},
	}}
	if _, err := Marshal(message); !errors.Is(err, ErrDuplicateObject) {
		t.Fatalf("Marshal error = %v, want %v", err, ErrDuplicateObject)
	}
}

func TestInvalidSplitHasEquivalentError(t *testing.T) {
	raw := append([]byte(nil), encodeTestMessage(t, validMessage())...)
	putU32(raw[4:], uint32(MaxFrameSize+4))
	_, wholeErr := decodeOnce(raw)
	if !errors.Is(wholeErr, ErrFrameTooLarge) {
		t.Fatalf("whole error = %v", wholeErr)
	}

	for split := 1; split <= len(raw); split++ {
		decoder := NewDecoder()
		var err error
		for start := 0; start < len(raw) && err == nil; start += split {
			end := start + split
			if end > len(raw) {
				end = len(raw)
			}
			_, err = decoder.Write(raw[start:end])
		}
		if !errors.Is(err, ErrFrameTooLarge) || !errors.Is(wholeErr, ErrFrameTooLarge) {
			t.Fatalf("split %d error = %v, want %v", split, err, wholeErr)
		}
	}
}

func TestMalformedObjectSplitsAndRecovery(t *testing.T) {
	message := Message{Header: Header{Opcode: OpRequest, ClientType: 7}, Objects: []Object{
		{CNum: CNumHandle, CType: CTypeDefault, Data: make([]byte, 4)},
		{CNum: CNumContext, CType: CTypeDefault, Data: make([]byte, 4)},
	}}
	raw := encodeTestMessage(t, message)
	raw[11] = 3

	for split := 1; split <= len(raw); split++ {
		decoder := NewDecoder()
		var err error
		for start := 0; start < len(raw) && err == nil; start += split {
			end := start + split
			if end > len(raw) {
				end = len(raw)
			}
			_, err = decoder.Write(raw[start:end])
		}
		if !errors.Is(err, ErrInvalidObjectLength) {
			t.Fatalf("split %d error = %v, want %v", split, err, ErrInvalidObjectLength)
		}
		if message, nextErr := decoder.Next(); message != nil || !errors.Is(nextErr, ErrInvalidObjectLength) {
			t.Fatalf("split %d Next = (%v, %v)", split, message, nextErr)
		}
	}

	decoder := NewDecoder()
	if _, err := decoder.Write(raw); !errors.Is(err, ErrInvalidObjectLength) {
		t.Fatalf("Write malformed error = %v", err)
	}
	if _, err := decoder.Next(); !errors.Is(err, ErrInvalidObjectLength) {
		t.Fatalf("Next malformed error = %v", err)
	}
	valid := encodeTestMessage(t, validMessage())
	if _, err := decoder.Write(valid); err != nil {
		t.Fatalf("recovered Write error = %v", err)
	}
	recovered, err := decoder.Next()
	if err != nil || recovered == nil || string(recovered.Raw()) != string(valid) {
		t.Fatalf("recovered frame = (%v, %v)", recovered, err)
	}
}

func TestHeaderErrorRecovery(t *testing.T) {
	bad := append([]byte(nil), encodeTestMessage(t, validMessage())...)
	bad[0] = 0x21
	decoder := NewDecoder()
	if _, err := decoder.Write(bad); !errors.Is(err, ErrUnsupportedVersion) {
		t.Fatalf("Write error = %v", err)
	}
	if _, err := decoder.Next(); !errors.Is(err, ErrUnsupportedVersion) {
		t.Fatalf("Next error = %v", err)
	}

	valid := encodeTestMessage(t, validMessage())
	if _, err := decoder.Write(valid); err != nil {
		t.Fatalf("recovered Write error = %v", err)
	}
	message, err := decoder.Next()
	if err != nil || message == nil {
		t.Fatalf("recovered frame = (%v, %v)", message, err)
	}
}

func TestMaximumFrameAccepted(t *testing.T) {
	maxMessage := Message{Header: Header{Opcode: OpClientOpen, ClientType: 1}, Objects: []Object{
		{CNum: CNumPEPIdentification, CType: CTypeDefault, Data: make([]byte, 4)},
	}}
	remaining := MaxFrameSize - headerSize - 8
	objectLength := 8
	if objectLength > remaining {
		objectLength = remaining
	}
	for remaining > 0 {
		if objectLength > remaining {
			objectLength = remaining
		}
		maxMessage.Objects = append(maxMessage.Objects, Object{
			CNum:  CNumClientSI,
			CType: CTypeDefault,
			Data:  make([]byte, objectLength-objectHeaderSize),
		})
		remaining -= objectLength
	}
	raw := encodeTestMessage(t, maxMessage)
	if len(raw) != MaxFrameSize {
		t.Fatalf("encoded length = %d, want %d", len(raw), MaxFrameSize)
	}

	decoder := NewDecoder()
	n, err := decoder.Write(raw[:headerSize-1])
	if err != nil || n != headerSize-1 {
		t.Fatalf("partial header Write = (%d, %v)", n, err)
	}
	n, err = decoder.Write(raw[headerSize-1:])
	if err != nil || n != MaxFrameSize-headerSize+1 {
		t.Fatalf("body Write = (%d, %v)", n, err)
	}
	message, err := decoder.Next()
	if err != nil || message == nil || int(message.Header.Length) != MaxFrameSize {
		t.Fatalf("Next = (%v, %v)", message, err)
	}
}

func TestWriteRequiresDrainingCompletedFrame(t *testing.T) {
	raw := encodeTestMessage(t, validMessage())
	decoder := NewDecoder()
	if _, err := decoder.Write(raw); err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(raw); !errors.Is(err, ErrFrameNotDrained) {
		t.Fatalf("second Write error = %v, want %v", err, ErrFrameNotDrained)
	}
	if _, err := decoder.Next(); err != nil {
		t.Fatal(err)
	}
	if _, err := decoder.Write(raw); err != nil {
		t.Fatalf("Write after drain error = %v", err)
	}
}

func TestConcurrentDecodersHaveNoSharedState(t *testing.T) {
	raw := encodeTestMessage(t, validMessage())
	const goroutines = 32
	var wait sync.WaitGroup
	errs := make(chan error, goroutines)
	for i := 0; i < goroutines; i++ {
		wait.Add(1)
		go func() {
			defer wait.Done()
			decoder := NewDecoder()
			for j := 0; j < 100; j++ {
				for offset := 0; offset < len(raw); offset++ {
					if _, err := decoder.Write(raw[offset : offset+1]); err != nil {
						errs <- err
						return
					}
				}
				message, err := decoder.Next()
				if err != nil || message == nil || string(message.Raw()) != string(raw) {
					errs <- fmt.Errorf("bad frame: %v", err)
					return
				}
			}
		}()
	}
	wait.Wait()
	close(errs)
	for err := range errs {
		t.Fatal(err)
	}
}

func TestAppendMessageReusesBuffer(t *testing.T) {
	prefix := []byte{1, 2, 3}
	raw, err := AppendMessage(prefix, validMessage())
	if err != nil {
		t.Fatal(err)
	}
	if string(raw[:len(prefix)]) != string(prefix) {
		t.Fatal("prefix was not retained")
	}
	decoded, err := decodeOnce(raw[len(prefix):])
	if err != nil || decoded == nil {
		t.Fatalf("decoded appended frame = (%v, %v)", decoded, err)
	}
}

func TestMarshalRejectsConflictingLength(t *testing.T) {
	message := validMessage()
	message.Header.Length = 12
	if _, err := Marshal(message); !errors.Is(err, ErrConflictingLength) {
		t.Fatalf("error = %v, want %v", err, ErrConflictingLength)
	}
}

func TestDecodeObjectCannotReadBeyondMessage(t *testing.T) {
	message := Message{Header: Header{Opcode: OpReport, ClientType: 9}, Objects: []Object{
		{CNum: CNumHandle, CType: CTypeDefault, Data: make([]byte, 4)},
		{CNum: CNumReportType, CType: CTypeDefault, Data: make([]byte, 4)},
	}}
	raw := encodeTestMessage(t, message)
	raw[11] = 20
	if _, err := decodeOnce(raw); !errors.Is(err, ErrObjectOverflow) {
		t.Fatalf("error = %v", err)
	}
}

func BenchmarkDecoderKeepAlive(b *testing.B) {
	raw, err := Marshal(validMessage())
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		decoder := NewDecoder()
		if _, err := decoder.Write(raw); err != nil {
			b.Fatal(err)
		}
		message, err := decoder.Next()
		if err != nil || message == nil {
			b.Fatalf("Next = (%v, %v)", message, err)
		}
	}
}

func BenchmarkMarshalKeepAlive(b *testing.B) {
	message := validMessage()
	b.ReportAllocs()
	b.SetBytes(int64(headerSize))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := Marshal(message); err != nil {
			b.Fatal(err)
		}
	}
}

func decodeOnce(raw []byte) (*Message, error) {
	decoder := NewDecoder()
	if _, err := decoder.Write(raw); err != nil {
		return nil, err
	}
	return decoder.Next()
}

func equalMessageResult(got *Message, gotErr error, want *Message, wantErr error) bool {
	if !sameSentinel(gotErr, wantErr) || (got == nil) != (want == nil) {
		return false
	}
	if got == nil {
		return true
	}
	return got.Header == want.Header && string(got.Raw()) == string(want.Raw()) &&
		len(got.Objects) == len(want.Objects)
}

func putU32(b []byte, value uint32) {
	binary.BigEndian.PutUint32(b, value)
}

func sameSentinel(got, want error) bool {
	if got == nil || want == nil {
		return got == want
	}
	sentinels := []error{
		ErrInvalidArgument,
		ErrFrameNotDrained,
		ErrUnsupportedVersion,
		ErrReservedFlag,
		ErrUnknownOpcode,
		ErrShortMessageLength,
		ErrUnalignedMessageLength,
		ErrFrameTooLarge,
		ErrTruncatedObjectHeader,
		ErrInvalidObjectLength,
		ErrUnalignedObjectLength,
		ErrObjectOverflow,
		ErrUnknownObjectType,
		ErrInvalidObjectSize,
		ErrUnexpectedObject,
		ErrDuplicateObject,
		ErrMissingRequiredObject,
		ErrConflictingLength,
	}
	for _, candidate := range sentinels {
		if errors.Is(got, candidate) {
			return errors.Is(want, candidate)
		}
	}
	return got.Error() == want.Error()
}

var _ io.Writer = (*Decoder)(nil)
