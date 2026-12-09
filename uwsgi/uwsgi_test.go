package uwsgi

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"math/rand"
	"testing"
)

func encodeVar(dst []byte, key, value string) []byte {
	var length [2]byte
	binary.LittleEndian.PutUint16(length[:], uint16(len(key)))
	dst = append(dst, length[:]...)
	dst = append(dst, key...)
	binary.LittleEndian.PutUint16(length[:], uint16(len(value)))
	dst = append(dst, length[:]...)
	dst = append(dst, value...)
	return dst
}

func makePacket(t *testing.T, modifier1, modifier2 byte, dictionary, body []byte) []byte {
	t.Helper()
	data := append(append([]byte{}, dictionary...), body...)
	if len(data) > MaxDataSize {
		t.Fatalf("test packet too large: %d", len(data))
	}
	packet := []byte{modifier1, 0, 0, modifier2}
	binary.LittleEndian.PutUint16(packet[1:3], uint16(len(data)))
	return append(packet, data...)
}

func requireFrameEqual(t *testing.T, got, want *Frame) {
	t.Helper()
	if got == nil {
		t.Fatal("got nil frame")
	}
	if got.Modifier1 != want.Modifier1 || got.Modifier2 != want.Modifier2 {
		t.Fatalf("modifiers = (%d,%d), want (%d,%d)", got.Modifier1, got.Modifier2, want.Modifier1, want.Modifier2)
	}
	if !bytes.Equal(got.Data, want.Data) || !bytes.Equal(got.Body, want.Body) {
		t.Fatalf("data/body mismatch\ngot data: %q\ngot body: %q\nwant data: %q\nwant body: %q", got.Data, got.Body, want.Data, want.Body)
	}
	if len(got.Vars) != len(want.Vars) {
		t.Fatalf("vars length = %d, want %d", len(got.Vars), len(want.Vars))
	}
	for i := range want.Vars {
		if !bytes.Equal(got.Vars[i].Key, want.Vars[i].Key) || !bytes.Equal(got.Vars[i].Value, want.Vars[i].Value) {
			t.Fatalf("var %d = (%q,%q), want (%q,%q)", i, got.Vars[i].Key, got.Vars[i].Value, want.Vars[i].Key, want.Vars[i].Value)
		}
	}
}

func TestDecodeRequestFrame(t *testing.T) {
	dictionary := []byte{0, 0}
	binary.LittleEndian.PutUint16(dictionary[0:2], 30)
	dictionary = encodeVar(dictionary, "METHOD", "POST")
	dictionary = encodeVar(dictionary, "PATH_INFO", "/")
	body := []byte("hello body")
	packet := makePacket(t, 0, 7, dictionary, body)

	frame, err := Decode(packet)
	if err != nil {
		t.Fatal(err)
	}
	requireFrameEqual(t, frame, &Frame{
		Modifier1: 0,
		Modifier2: 7,
		Data:      packet[HeaderSize:],
		Body:      body,
		Vars: []Variable{
			{Key: []byte("METHOD"), Value: []byte("POST")},
			{Key: []byte("PATH_INFO"), Value: []byte("/")},
		},
	})
}

func TestDecodeNonZeroModifierKeepsRawBody(t *testing.T) {
	raw := []byte{20, 0, 255}
	packet := makePacket(t, 172, 33, raw, nil)

	frame, err := Decode(packet)
	if err != nil {
		t.Fatal(err)
	}
	requireFrameEqual(t, frame, &Frame{Modifier1: 172, Modifier2: 33, Data: raw, Body: raw})
}

func TestEmptyAndInvalidDictionary(t *testing.T) {
	empty, err := Decode(makePacket(t, 0, 0, nil, nil))
	if err != nil {
		t.Fatal(err)
	}
	if len(empty.Data) != 0 || len(empty.Body) != 0 || len(empty.Vars) != 0 {
		t.Fatalf("empty frame = %#v", empty)
	}

	malformed := makePacket(t, 0, 0, []byte{1, 0}, nil)
	_, err = Decode(malformed)
	var parseErr *ParseError
	if !errors.As(err, &parseErr) || !errors.Is(err, ErrInvalidDictSize) {
		t.Fatalf("error = %v, want %v", err, ErrInvalidDictSize)
	}
	if parseErr.Offset != HeaderSize {
		t.Fatalf("offset = %d, want %d", parseErr.Offset, HeaderSize)
	}
}

func TestDecoderWorkingMemoryBound(t *testing.T) {
	data := bytes.Repeat([]byte{'x'}, MaxDataSize)
	packet := makePacket(t, 1, 0, data, nil)
	decoder := NewDecoder()
	consumed, frame, err := decoder.Feed(packet)
	if err != nil {
		t.Fatal(err)
	}
	if consumed != len(packet) || frame == nil {
		t.Fatalf("consumed=%d frame=%v", consumed, frame)
	}
	if len(decoder.pending) > HeaderSize || len(frame.Data) > MaxDataSize {
		t.Fatalf("decoder retained pending=%d payload=%d", len(decoder.pending), len(frame.Data))
	}
	if HeaderSize+len(decoder.pending)+len(frame.Data) > 4<<20 {
		t.Fatal("frame working memory exceeds 4 MiB")
	}
}

func TestRoundTrip(t *testing.T) {
	request := Frame{
		Modifier1: 0,
		Modifier2: 9,
		Body:      []byte("payload"),
		Vars: []Variable{
			{Key: []byte("A"), Value: []byte("1")},
			{Key: []byte("B"), Value: []byte("two")},
		},
	}
	packet, err := Marshal(request)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := Decode(packet)
	if err != nil {
		t.Fatal(err)
	}
	requireFrameEqual(t, decoded, &Frame{
		Modifier1: request.Modifier1,
		Modifier2: request.Modifier2,
		Body:      request.Body,
		Vars:      request.Vars,
		Data:      decoded.Data,
	})

	raw := Frame{Modifier1: 1, Modifier2: 2, Data: []byte("raw")}
	rawPacket, err := Marshal(raw)
	if err != nil {
		t.Fatal(err)
	}
	decodedRaw, err := Decode(rawPacket)
	if err != nil {
		t.Fatal(err)
	}
	requireFrameEqual(t, decodedRaw, &Frame{Modifier1: 1, Modifier2: 2, Data: raw.Data, Body: raw.Data})
}

func TestIncrementalEquivalenceEverySplit(t *testing.T) {
	dictionary := []byte{0, 0}
	binary.LittleEndian.PutUint16(dictionary[0:2], 23)
	dictionary = encodeVar(dictionary, "X", "y")
	dictionary = encodeVar(dictionary, "K", "value")
	packets := [][]byte{
		makePacket(t, 0, 1, dictionary, []byte(" body")),
		makePacket(t, 0, 2, []byte{0, 0}, nil),
		makePacket(t, 42, 3, []byte("raw request body"), nil),
	}

	for _, packet := range packets {
		want, wantErr := Decode(packet)
		for split := 0; split <= len(packet); split++ {
			decoder := NewDecoder()
			firstConsumed, first, err := decoder.Feed(packet[:split])
			if split < len(packet) && (first != nil || err != nil || firstConsumed != split) {
				t.Fatalf("split %d produced early frame/error: consumed=%d frame=%v err=%v", split, firstConsumed, first, err)
			}
			gotConsumed, secondFrame, err := decoder.Feed(packet[split:])
			if wantErr != nil {
				if !errors.Is(err, wantErr.(*ParseError).Err) || err.Error() != wantErr.Error() {
					t.Fatalf("split %d error = %v, want %v", split, err, wantErr)
				}
				continue
			}
			if err != nil {
				t.Fatalf("split %d: %v", split, err)
			}
			got := first
			if got == nil {
				got = secondFrame
			}
			if firstConsumed+gotConsumed != len(packet) {
				t.Fatalf("split %d consumed %d, want %d", split, firstConsumed+gotConsumed, len(packet))
			}
			requireFrameEqual(t, got, want)
		}
	}
}

func TestRandomIncrementalStreams(t *testing.T) {
	random := rand.New(rand.NewSource(42))
	var completeStream []byte
	var expected []*Frame
	for i := 0; i < 64; i++ {
		var packet []byte
		var err error
		if i%3 == 0 {
			vars := []Variable{{Key: []byte(fmt.Sprintf("K%d", i)), Value: []byte("v")}}
			packet, err = Marshal(Frame{Modifier1: 0, Modifier2: byte(i), Vars: vars, Body: []byte{byte(i)}})
		} else {
			packet, err = Marshal(Frame{Modifier1: byte(i % 3), Modifier2: byte(i), Data: []byte{byte(i)}})
		}
		if err != nil {
			t.Fatal(err)
		}
		completeStream = append(completeStream, packet...)
		frame, err := Decode(packet)
		if err != nil {
			t.Fatal(err)
		}
		expected = append(expected, frame)
	}

	for trial := 0; trial < 32; trial++ {
		stream := append([]byte{}, completeStream...)
		decoder := NewDecoder()
		gotCount := 0
		for len(stream) > 0 {
			n := random.Intn(12) + 1
			if n > len(stream) {
				n = len(stream)
			}
			consumed, frame, err := decoder.Feed(stream[:n])
			if err != nil {
				t.Fatal(err)
			}
			stream = stream[consumed:]
			if frame != nil {
				requireFrameEqual(t, frame, expected[gotCount])
				gotCount++
				decoder.Reset()
			}
		}
		if gotCount != len(expected) {
			t.Fatalf("decoded %d frames, want %d", gotCount, len(expected))
		}
	}
}

func TestFeedDoesNotConsumeNextFrameBeforeReset(t *testing.T) {
	first, err := Marshal(Frame{Modifier1: 0, Vars: []Variable{{Key: []byte("A"), Value: []byte("1")}}})
	if err != nil {
		t.Fatal(err)
	}
	second, err := Marshal(Frame{Modifier1: 1, Data: []byte("raw")})
	if err != nil {
		t.Fatal(err)
	}
	stream := append(append([]byte{}, first...), second...)

	decoder := NewDecoder()
	consumed, frame, err := decoder.Feed(stream)
	if err != nil {
		t.Fatal(err)
	}
	if frame == nil || consumed != len(first) {
		t.Fatalf("consumed=%d frame=%v, want %d", consumed, frame, len(first))
	}
	consumed, frame, err = decoder.Feed(stream[consumed:])
	if err != nil || frame != nil || consumed != 0 {
		t.Fatalf("call before reset = consumed:%d frame:%v err:%v", consumed, frame, err)
	}
	decoder.Reset()
	consumed, frame, err = decoder.Feed(stream[len(first):])
	if err != nil {
		t.Fatal(err)
	}
	if frame == nil || consumed != len(second) {
		t.Fatalf("consumed=%d frame=%v, want %d", consumed, frame, len(second))
	}
}

func TestFeedStickyState(t *testing.T) {
	packet, err := Marshal(Frame{Modifier1: 0, Vars: []Variable{{Key: []byte("A"), Value: []byte("1")}}})
	if err != nil {
		t.Fatal(err)
	}
	decoder := NewDecoder()
	consumed, frame, err := decoder.Feed(packet)
	if err != nil || frame == nil || consumed != len(packet) {
		t.Fatalf("first feed = consumed:%d frame:%v err:%v", consumed, frame, err)
	}
	consumed, frame, err = decoder.Feed(packet)
	if err != nil || frame != nil || consumed != 0 {
		t.Fatalf("second feed = consumed:%d frame:%v err:%v", consumed, frame, err)
	}
	decoder.Reset()
	consumed, frame, err = decoder.Feed(packet)
	if err != nil || frame == nil || consumed != len(packet) {
		t.Fatalf("feed after reset = consumed:%d frame:%v err:%v", consumed, frame, err)
	}

	malformed := makePacket(t, 0, 0, []byte{5, 0}, nil)
	decoder = NewDecoder()
	_, _, wantErr := decoder.Feed(malformed)
	if !errors.Is(wantErr, ErrDictSize) {
		t.Fatalf("error = %v, want %v", wantErr, ErrDictSize)
	}
	consumed, frame, err = decoder.Feed(malformed)
	if !errors.Is(err, ErrDictSize) || frame != nil || consumed != 0 {
		t.Fatalf("error feed = consumed:%d frame:%v err:%v", consumed, frame, err)
	}
}

func TestInvalidFrameFields(t *testing.T) {
	if _, err := Marshal(Frame{Modifier1: 0, Data: []byte("x")}); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("modifier0 Data error = %v", err)
	}
	if _, err := Marshal(Frame{Modifier1: 1, Vars: []Variable{{Key: []byte("A"), Value: []byte("1")}}}); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("raw Vars error = %v", err)
	}
	if _, err := Marshal(Frame{Modifier1: 1, Body: []byte("x")}); !errors.Is(err, ErrInvalidFrame) {
		t.Fatalf("raw Body error = %v", err)
	}
}

func TestDictionaryErrorsAndOffsets(t *testing.T) {
	tests := []struct {
		name       string
		packet     []byte
		wantErr    error
		wantOffset int
	}{
		{
			name:       "dictionary size exceeds data",
			packet:     makePacket(t, 0, 0, []byte{5, 0}, nil),
			wantErr:    ErrDictSize,
			wantOffset: HeaderSize,
		},
		{
			name:       "key length crosses dictionary tail",
			packet:     makePacket(t, 0, 0, []byte{3, 0, 2}, nil),
			wantErr:    ErrVarLenTruncated,
			wantOffset: HeaderSize + 2,
		},
		{
			name:       "key data crosses dictionary tail",
			packet:     makePacket(t, 0, 0, []byte{4, 0, 3, 0, 'a'}, nil),
			wantErr:    ErrVarDataTruncated,
			wantOffset: HeaderSize + 2,
		},
		{
			name:       "value length crosses dictionary tail",
			packet:     makePacket(t, 0, 0, []byte{6, 0, 1, 0, 'a', 0}, nil),
			wantErr:    ErrVarLenTruncated,
			wantOffset: HeaderSize + 5,
		},
		{
			name:       "value data crosses dictionary tail",
			packet:     makePacket(t, 0, 0, []byte{7, 0, 1, 0, 'a', 3, 0}, nil),
			wantErr:    ErrVarDataTruncated,
			wantOffset: HeaderSize + 5,
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			for split := 0; split <= len(tt.packet); split++ {
				decoder := NewDecoder()
				firstConsumed, _, _ := decoder.Feed(tt.packet[:split])
				_, _, err := decoder.Feed(tt.packet[split:])
				var parseErr *ParseError
				if !errors.As(err, &parseErr) || !errors.Is(err, tt.wantErr) {
					t.Fatalf("split %d error = %v, want %v", split, err, tt.wantErr)
				}
				if firstConsumed != split || parseErr.Offset != tt.wantOffset {
					t.Fatalf("split %d consumed/offset = %d/%d, want %d/%d", split, firstConsumed, parseErr.Offset, split, tt.wantOffset)
				}
			}
		})
	}
}

func TestConcurrentDecoders(t *testing.T) {
	packet, err := Marshal(Frame{
		Modifier1: 0,
		Vars:      []Variable{{Key: []byte("METHOD"), Value: []byte("GET")}},
	})
	if err != nil {
		t.Fatal(err)
	}
	done := make(chan struct{})
	for worker := 0; worker < 32; worker++ {
		go func() {
			defer func() { done <- struct{}{} }()
			decoder := NewDecoder()
			for i := 0; i < 1000; i++ {
				consumed, frame, err := decoder.Feed(packet)
				if err != nil || frame == nil || consumed != len(packet) {
					t.Errorf("decode failed: consumed=%d frame=%v err=%v", consumed, frame, err)
					return
				}
				decoder.Reset()
			}
		}()
	}
	for worker := 0; worker < 32; worker++ {
		<-done
	}
}

func BenchmarkDecode(b *testing.B) {
	packet, err := Marshal(Frame{
		Modifier1: 0,
		Modifier2: 0,
		Vars: []Variable{
			{Key: []byte("METHOD"), Value: []byte("GET")},
			{Key: []byte("PATH_INFO"), Value: []byte("/")},
		},
		Body: []byte("body"),
	})
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.SetBytes(int64(len(packet)))
	for i := 0; i < b.N; i++ {
		frame, err := Decode(packet)
		if err != nil {
			b.Fatal(err)
		}
		if frame.Modifier1 != 0 || len(frame.Vars) != 2 {
			b.Fatal("bad frame")
		}
	}
}
