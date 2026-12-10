package bmp_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"net"
	"reflect"
	"sync"
	"testing"

	"prescreen.local/ps-6b62ba2d85/bmp"
)

type decodeResult struct {
	Messages []*bmp.Message
	Code     bmp.ErrorCode
	Offset   int64
	Err      string
}

func decodeAll(reader io.Reader, options ...bmp.Option) decodeResult {
	decoder := bmp.NewDecoder(reader, options...)
	var messages []*bmp.Message
	for {
		message, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return decodeResult{Messages: messages}
		}
		if err != nil {
			var decodeError *bmp.DecodeError
			if errors.As(err, &decodeError) {
				return decodeResult{
					Messages: messages,
					Code:     decodeError.Code,
					Offset:   decodeError.Offset,
					Err:      err.Error(),
				}
			}
			return decodeResult{Messages: messages, Err: err.Error()}
		}
		messages = append(messages, message)
	}
}

func mustEncode(tb testing.TB, message *bmp.Message) []byte {
	tb.Helper()
	raw, err := bmp.Encode(message)
	if err != nil {
		tb.Fatalf("encode %s: %v", message.Type, err)
	}
	return raw
}

func mustParse(tb testing.TB, raw []byte) *bmp.Message {
	tb.Helper()
	message, err := bmp.ParseMessage(raw)
	if err != nil {
		tb.Fatalf("parse BMP frame: %v", err)
	}
	return message
}

func peerHeader(tb testing.TB, ipv6 bool) *bmp.PeerHeader {
	tb.Helper()
	peer := &bmp.PeerHeader{
		Type:                  bmp.PeerTypeRDInstance,
		Flags:                 bmp.PeerFlagPostPolicy | bmp.PeerFlagLegacyASPath,
		AS:                    64512,
		BGPID:                 [4]byte{10, 0, 0, 1},
		TimestampSeconds:      1765000000,
		TimestampMicroseconds: 987654,
		Distinguisher:         [8]byte{0, 0, 0, 0, 0, 0, 0, 1},
	}
	if ipv6 {
		peer.Flags |= bmp.PeerFlagIPv6
		copy(peer.Address[:], net.ParseIP("2001:db8:1::2").To16())
		return peer
	}
	if err := peer.SetIP(net.ParseIP("10.1.2.3")); err != nil {
		tb.Fatalf("set IPv4 peer address: %v", err)
	}
	return peer
}

func bgpUpdatePDU() []byte {
	pdu := make([]byte, 40)
	for index := 0; index < 16; index++ {
		pdu[index] = 0xff
	}
	binary.BigEndian.PutUint16(pdu[16:18], uint16(len(pdu)))
	pdu[18] = 2 // BGP UPDATE
	return pdu
}

func bgpNotificationPDU() []byte {
	pdu := make([]byte, 21)
	for index := 0; index < 16; index++ {
		pdu[index] = 0xff
	}
	binary.BigEndian.PutUint16(pdu[16:18], uint16(len(pdu)))
	pdu[18] = 3 // BGP NOTIFICATION
	pdu[19] = 6 // Cease
	pdu[20] = 3 // Peer deconfigured
	return pdu
}

func tlvBytes(typeCode uint16, value []byte) []byte {
	out := make([]byte, 4+len(value))
	binary.BigEndian.PutUint16(out[0:2], typeCode)
	binary.BigEndian.PutUint16(out[2:4], uint16(len(value)))
	copy(out[4:], value)
	return out
}

func mixedMessages(tb testing.TB) []*bmp.Message {
	tb.Helper()
	afiSAFIGauge := make([]byte, 11)
	binary.BigEndian.PutUint16(afiSAFIGauge[0:2], 1) // IPv4
	afiSAFIGauge[2] = 1                              // UNICAST
	binary.BigEndian.PutUint64(afiSAFIGauge[3:11], 12345)

	statUint64 := make([]byte, 8)
	binary.BigEndian.PutUint64(statUint64, 9876543210)
	statUint32 := make([]byte, 4)
	binary.BigEndian.PutUint32(statUint32, 42)

	var localIPv4 [16]byte
	copy(localIPv4[12:16], net.ParseIP("10.1.2.4").To4())

	return []*bmp.Message{
		{
			Type: bmp.TypeInitiation,
			Body: &bmp.Initiation{Information: []bmp.TLV{
				{Type: bmp.InitiationTLVString, Value: []byte("collector-test")},
				{Type: bmp.InitiationTLVSysDescr, Value: []byte("RouterOS 7.18")},
				{Type: bmp.InitiationTLVSysName, Value: []byte("core-rtr-01")},
			}},
		},
		{
			Type: bmp.TypeTermination,
			Body: &bmp.Termination{Information: []bmp.TLV{
				{Type: bmp.TerminationTLVReason, Value: []byte{bmp.TerminationReasonRedundantConnection}},
				{Type: bmp.TerminationTLVString, Value: []byte("switching to standby collector")},
			}},
		},
		{
			Type:       bmp.TypePeerUp,
			PeerHeader: peerHeader(tb, false),
			Body: &bmp.PeerUp{
				LocalAddress: localIPv4,
				LocalPort:    179,
				RemotePort:   49152,
				Information: []bmp.TLV{
					{Type: bmp.InitiationTLVSysName, Value: []byte("core-rtr-01")},
				},
			},
		},
		{
			Type:       bmp.TypePeerDown,
			PeerHeader: peerHeader(tb, false),
			Body: &bmp.PeerDown{
				Reason: bmp.PeerDownLocalClosedWithNotification,
				Data:   bgpNotificationPDU(),
			},
		},
		{
			Type:       bmp.TypePeerDown,
			PeerHeader: peerHeader(tb, false),
			Body: &bmp.PeerDown{
				Reason: bmp.PeerDownLocalClosedNoNotification,
				Data:   []byte{0x00, 0x07},
			},
		},
		{
			Type:       bmp.TypeRouteMonitoring,
			PeerHeader: peerHeader(tb, false),
			Body:       &bmp.RouteMonitoring{BGP: bgpUpdatePDU()},
		},
		{
			Type:       bmp.TypeStatisticsReport,
			PeerHeader: peerHeader(tb, false),
			Body: bmp.NewStatisticsReport(
				bmp.Statistic{Type: 0, Value: []byte{0, 0, 0, 123}},
				bmp.Statistic{Type: 1, Value: []byte{0, 0, 0, 7}},
				bmp.Statistic{Type: 7, Value: statUint32},
				bmp.Statistic{Type: 8, Value: statUint64},
				bmp.Statistic{Type: 9, Value: afiSAFIGauge},
				bmp.Statistic{Type: 200, Value: []byte{1, 2, 3}},
			),
		},
		{
			Type:       bmp.TypeRouteMonitoring,
			PeerHeader: peerHeader(tb, true),
			Body:       &bmp.RouteMonitoring{BGP: bgpUpdatePDU()},
		},
		{
			Type:       bmp.TypePeerUp,
			PeerHeader: peerHeader(tb, true),
			Body: &bmp.PeerUp{
				LocalAddress: [16]byte{},
				LocalPort:    179,
				RemotePort:   51000,
				Information: []bmp.TLV{
					{Type: bmp.InitiationTLVString, Value: []byte("ipv6-core")},
				},
			},
		},
		{
			Type:       bmp.TypePeerDown,
			PeerHeader: peerHeader(tb, true),
			Body: &bmp.PeerDown{
				Reason: bmp.PeerDownTLVDataFollows,
				Data:   tlvBytes(3, []byte("vrf-red")),
			},
		},
		{
			Type:       bmp.TypeRouteMirroring,
			PeerHeader: peerHeader(tb, false),
			Body: &bmp.RouteMirroring{TLVs: []bmp.TLV{
				{Type: 0, Value: bgpUpdatePDU()},
				{Type: 1, Value: []byte{0x00, 0x00}},
			}},
		},
	}
}

func encodedMixedFrames(tb testing.TB) [][]byte {
	tb.Helper()
	messages := mixedMessages(tb)
	frames := make([][]byte, len(messages))
	for index, message := range messages {
		frames[index] = mustEncode(tb, message)
	}
	return frames
}

func repeatedMixedStream(tb testing.TB, repetitions int) ([]byte, int) {
	tb.Helper()
	frames := encodedMixedFrames(tb)
	var stream []byte
	count := 0
	for repetition := 0; repetition < repetitions; repetition++ {
		for _, frame := range frames {
			stream = append(stream, frame...)
			count++
		}
	}
	return stream, count
}

type byteAtReader struct {
	data []byte
	pos  int
}

func (r *byteAtReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	if len(p) == 0 {
		return 0, nil
	}
	p[0] = r.data[r.pos]
	r.pos++
	return 1, nil
}

func fixedChunks(data []byte, size int) [][]byte {
	var chunks [][]byte
	for pos := 0; pos < len(data); pos += size {
		end := pos + size
		if end > len(data) {
			end = len(data)
		}
		chunks = append(chunks, data[pos:end])
	}
	return chunks
}

func randomChunks(data []byte, seed int64, maxSize int) [][]byte {
	random := rand.New(rand.NewSource(seed))
	var chunks [][]byte
	for pos := 0; pos < len(data); {
		size := 1 + random.Intn(maxSize)
		if remaining := len(data) - pos; size > remaining {
			size = remaining
		}
		chunks = append(chunks, data[pos:pos+size])
		pos += size
	}
	return chunks
}

func TestAllMessageTypesRoundTrip(t *testing.T) {
	for _, original := range mixedMessages(t) {
		raw := mustEncode(t, original)
		decoded := mustParse(t, raw)

		if decoded.Type != original.Type {
			t.Fatalf("type mismatch: got %d want %d", decoded.Type, original.Type)
		}
		if !bytes.Equal(decoded.Raw, raw) {
			t.Fatalf("decoded Raw is not the complete encoded frame for %s", original.Type)
		}
		reencoded := mustEncode(t, decoded)
		if !bytes.Equal(reencoded, raw) {
			t.Fatalf("re-encoding %s differs from original wire bytes", original.Type)
		}

		normalized := *decoded
		normalized.Raw = nil
		normalized.Offset = 0
		if !reflect.DeepEqual(&normalized, original) {
			t.Fatalf("semantic round-trip mismatch for %s:\nwant: %#v\ngot:  %#v",
				original.Type, original, &normalized)
		}
	}
}

func TestCommonHeaderAndIPv4AddressLayout(t *testing.T) {
	raw := []byte{
		3, 0, 0, 0, 14, byte(bmp.TypeInitiation),
		0, 0, 0, 4, 't', 'e', 's', 't',
	}
	message := mustParse(t, raw)
	if message.Type != bmp.TypeInitiation {
		t.Fatalf("unexpected type %s", message.Type)
	}
	initiation, ok := message.Body.(*bmp.Initiation)
	if !ok || len(initiation.Information) != 1 {
		t.Fatalf("unexpected initiation body %#v", message.Body)
	}
	if string(initiation.Information[0].Value) != "test" {
		t.Fatalf("unexpected TLV value %q", initiation.Information[0].Value)
	}

	peer := peerHeader(t, false)
	up := &bmp.Message{
		Type:       bmp.TypePeerUp,
		PeerHeader: peer,
		Body: &bmp.PeerUp{
			LocalPort:  179,
			RemotePort: 1234,
		},
	}
	encoded := mustEncode(t, up)
	if encoded[0] != bmp.Version || encoded[5] != byte(bmp.TypePeerUp) {
		t.Fatalf("bad common header: % x", encoded[:6])
	}
	if got := binary.BigEndian.Uint32(encoded[1:5]); int(got) != len(encoded) {
		t.Fatalf("header length %d does not match frame length %d", got, len(encoded))
	}
	addressStart := bmp.CommonHeaderSize + 10
	for index := addressStart; index < addressStart+12; index++ {
		if encoded[index] != 0 {
			t.Fatalf("IPv4 leading address bytes are not zero at %d: % x", index, encoded[addressStart:addressStart+16])
		}
	}
	if got := encoded[addressStart+12 : addressStart+16]; !bytes.Equal(got, net.ParseIP("10.1.2.3").To4()) {
		t.Fatalf("IPv4 address bytes = % x", got)
	}
}

type malformedCase struct {
	name       string
	data       []byte
	wantCode   bmp.ErrorCode
	wantOffset int64
}

func malformedCases(t *testing.T) []malformedCase {
	initiation := &bmp.Message{
		Type: bmp.TypeInitiation,
		Body: &bmp.Initiation{Information: []bmp.TLV{
			{Type: bmp.InitiationTLVSysName, Value: []byte("router")},
		}},
	}
	initFrame := mustEncode(t, initiation)

	route := &bmp.Message{
		Type:       bmp.TypeRouteMonitoring,
		PeerHeader: peerHeader(t, false),
		Body:       &bmp.RouteMonitoring{BGP: bgpUpdatePDU()},
	}
	routeFrame := mustEncode(t, route)

	stats := &bmp.Message{
		Type:       bmp.TypeStatisticsReport,
		PeerHeader: peerHeader(t, false),
		Body: bmp.NewStatisticsReport(bmp.Statistic{
			Type:  0,
			Value: []byte{0, 0, 0, 1},
		}),
	}
	statsFrame := mustEncode(t, stats)
	statsCountOffset := int64(bmp.CommonHeaderSize + bmp.PeerHeaderSize)
	statsLengthOffset := statsCountOffset + 4

	mutate := func(data []byte, index int, value byte) []byte {
		out := append([]byte(nil), data...)
		out[index] = value
		return out
	}
	setLength := func(data []byte, length uint32) []byte {
		out := append([]byte(nil), data...)
		binary.BigEndian.PutUint32(out[1:5], length)
		return out
	}
	setUint16 := func(data []byte, offset int, value uint16) []byte {
		out := append([]byte(nil), data...)
		binary.BigEndian.PutUint16(out[offset:offset+2], value)
		return out
	}

	tlvOverflow := []byte{
		3, 0, 0, 0, 12, byte(bmp.TypeInitiation),
		0, 0, 0, 10, 'a', 'b',
	}
	truncatedInit := initFrame[:len(initFrame)-4]

	return []malformedCase{
		{"invalid_version", mutate(initFrame, 0, 2), bmp.ErrInvalidVersion, 0},
		{"invalid_type", mutate(initFrame, 5, 99), bmp.ErrInvalidMessageType, 5},
		{"length_below_common_header", setLength(initFrame, 5), bmp.ErrInvalidMessageLength, 1},
		{
			"outer_length_shorter_than_peer_header",
			setLength(routeFrame, bmp.CommonHeaderSize+10),
			bmp.ErrPeerHeaderTruncated,
			int64(bmp.CommonHeaderSize + 10),
		},
		{
			"statistics_count_beyond_items",
			setUint16(statsFrame, int(statsCountOffset), 10),
			bmp.ErrStatisticsCountOutOfBounds,
			statsCountOffset + 10,
		},
		{
			"statistics_length_beyond_outer_payload",
			setUint16(statsFrame, int(statsLengthOffset), 100),
			bmp.ErrStatisticsLengthOutOfBounds,
			statsLengthOffset,
		},
		{"tlv_length_beyond_payload", tlvOverflow, bmp.ErrTLVLengthOutOfBounds, 8},
		{"truncated_declared_frame", truncatedInit, bmp.ErrTruncatedFrame, int64(len(truncatedInit))},
	}

}

func TestMalformedFramesAreRejectedWithoutPanic(t *testing.T) {
	for _, tc := range malformedCases(t) {
		t.Run(tc.name, func(t *testing.T) {
			result := decodeAll(bytes.NewReader(tc.data))
			if result.Code != tc.wantCode {
				t.Fatalf("decoder code = %q, want %q; error=%s", result.Code, tc.wantCode, result.Err)
			}
			if result.Offset != tc.wantOffset {
				t.Fatalf("decoder offset = %d, want %d", result.Offset, tc.wantOffset)
			}

			_, err := bmp.ParseMessage(tc.data)
			var decodeError *bmp.DecodeError
			if !errors.As(err, &decodeError) {
				t.Fatalf("ParseMessage error is not *DecodeError: %v", err)
			}
			if decodeError.Code != tc.wantCode || decodeError.Offset != tc.wantOffset {
				t.Fatalf("ParseMessage rejection = (%s,%d), want (%s,%d)",
					decodeError.Code, decodeError.Offset, tc.wantCode, tc.wantOffset)
			}
		})
	}
}

func TestEmptyStreamIsCleanEOFAndEmptyFrameRejected(t *testing.T) {
	result := decodeAll(bytes.NewReader(nil))
	if len(result.Messages) != 0 || result.Code != "" || result.Err != "" {
		t.Fatalf("empty stream result = %+v", result)
	}

	_, err := bmp.ParseMessage(nil)
	var decodeError *bmp.DecodeError
	if !errors.As(err, &decodeError) || decodeError.Code != bmp.ErrShortCommonHeader {
		t.Fatalf("ParseMessage(nil) error = %v", err)
	}
}

func TestMalformedFragmentationEquivalence(t *testing.T) {
	for _, tc := range malformedCases(t) {
		t.Run(tc.name, func(t *testing.T) {
			baseline := decodeAll(bytes.NewReader(tc.data))
			if baseline.Code != tc.wantCode || baseline.Offset != tc.wantOffset {
				t.Fatalf("baseline rejection = (%s,%d), want (%s,%d)",
					baseline.Code, baseline.Offset, tc.wantCode, tc.wantOffset)
			}

			readers := []struct {
				name   string
				reader io.Reader
			}{
				{"byte_by_byte", &byteAtReader{data: tc.data}},
				{"fixed_one", bmp.NewChunkReader(fixedChunks(tc.data, 1))},
				{"random_chunks", bmp.NewChunkReader(randomChunks(tc.data, 20261210, 11))},
			}
			for _, strategy := range readers {
				t.Run(strategy.name, func(t *testing.T) {
					result := decodeAll(strategy.reader)
					if result.Code != baseline.Code || result.Offset != baseline.Offset || result.Err != baseline.Err {
						t.Fatalf("rejection differs: got (%s,%d,%q), baseline (%s,%d,%q)",
							result.Code, result.Offset, result.Err, baseline.Code, baseline.Offset, baseline.Err)
					}
					if !reflect.DeepEqual(result.Messages, baseline.Messages) {
						t.Fatal("accepted events differ under fragmentation")
					}
				})
			}
		})
	}
}

func TestRandomBytesNeverPanic(t *testing.T) {
	random := rand.New(rand.NewSource(7854))
	for iteration := 0; iteration < 5000; iteration++ {
		data := make([]byte, random.Intn(200))
		if _, err := random.Read(data); err != nil {
			t.Fatal(err)
		}

		func() {
			defer func() {
				if recovered := recover(); recovered != nil {
					t.Fatalf("ParseMessage panicked on random bytes: %v", recovered)
				}
			}()
			_, _ = bmp.ParseMessage(data)
		}()

		result := decodeAll(bmp.NewChunkReader([][]byte{data}))
		_ = result

		if iteration < 200 {
			byteResult := decodeAll(&byteAtReader{data: data})
			_ = byteResult
		}
	}
}

func TestFragmentationEquivalenceForValidStream(t *testing.T) {
	stream, expectedCount := repeatedMixedStream(t, 8)
	baseline := decodeAll(bytes.NewReader(stream))
	if baseline.Err != "" || baseline.Code != "" {
		t.Fatalf("whole-stream decode failed: code=%q err=%s", baseline.Code, baseline.Err)
	}
	if len(baseline.Messages) != expectedCount {
		t.Fatalf("decoded %d messages, want %d", len(baseline.Messages), expectedCount)
	}

	strategies := []struct {
		name   string
		reader io.Reader
	}{
		{"one_byte", &byteAtReader{data: stream}},
		{"fixed_1", bmp.NewChunkReader(fixedChunks(stream, 1))},
		{"fixed_2", bmp.NewChunkReader(fixedChunks(stream, 2))},
		{"fixed_3", bmp.NewChunkReader(fixedChunks(stream, 3))},
		{"fixed_64", bmp.NewChunkReader(fixedChunks(stream, 64))},
		{"fixed_4096", bmp.NewChunkReader(fixedChunks(stream, 4096))},
		{"random_seed_1", bmp.NewChunkReader(randomChunks(stream, 1, 16))},
		{"random_seed_2", bmp.NewChunkReader(randomChunks(stream, 2, 64))},
		{"random_seed_3", bmp.NewChunkReader(randomChunks(stream, 3, 257))},
		{"random_seed_4", bmp.NewChunkReader(randomChunks(stream, 4, 1024))},
	}

	for _, strategy := range strategies {
		t.Run(strategy.name, func(t *testing.T) {
			result := decodeAll(strategy.reader)
			if result.Code != baseline.Code || result.Offset != baseline.Offset || result.Err != baseline.Err {
				t.Fatalf("rejection differs: got code=%q offset=%d err=%s; baseline code=%q offset=%d err=%s",
					result.Code, result.Offset, result.Err, baseline.Code, baseline.Offset, baseline.Err)
			}
			if !reflect.DeepEqual(result.Messages, baseline.Messages) {
				t.Fatalf("decoded events differ from whole-stream strategy")
			}
		})
	}
}

func TestFragmentationEquivalenceForRejectionAfterEvent(t *testing.T) {
	good := encodedMixedFrames(t)[0]
	bad := append([]byte(nil), good...)
	bad[0] = 2 // illegal version
	stream := append(append([]byte(nil), good...), bad...)

	baseline := decodeAll(bytes.NewReader(stream))
	if len(baseline.Messages) != 1 {
		t.Fatalf("expected one accepted event before rejection, got %d", len(baseline.Messages))
	}
	if baseline.Code != bmp.ErrInvalidVersion || baseline.Offset != int64(len(good)) {
		t.Fatalf("unexpected baseline rejection: %+v", baseline)
	}

	readers := []struct {
		name   string
		reader io.Reader
	}{
		{"bytes", bytes.NewReader(stream)},
		{"byte_by_byte", &byteAtReader{data: stream}},
		{"fixed_chunks", bmp.NewChunkReader(fixedChunks(stream, 7))},
		{"random_chunks", bmp.NewChunkReader(randomChunks(stream, 99, 31))},
	}
	for _, strategy := range readers {
		t.Run(strategy.name, func(t *testing.T) {
			result := decodeAll(strategy.reader)
			if len(result.Messages) != len(baseline.Messages) ||
				result.Code != baseline.Code || result.Offset != baseline.Offset {
				t.Fatalf("result %+v differs from baseline %+v", result, baseline)
			}
			if !reflect.DeepEqual(result.Messages, baseline.Messages) {
				t.Fatal("accepted event differs under fragmentation")
			}
		})
	}
}

func TestDecoderCacheLimitIsStrict(t *testing.T) {
	small := mustEncode(t, &bmp.Message{
		Type: bmp.TypeInitiation,
		Body: &bmp.Initiation{Information: []bmp.TLV{
			{Type: bmp.InitiationTLVString, Value: []byte("x")},
		}},
	})
	if bmp.DefaultMaxBufferBytes != 4<<20 {
		t.Fatalf("default limit = %d, want 4 MiB", bmp.DefaultMaxBufferBytes)
	}

	decoder := bmp.NewDecoder(bytes.NewReader(small), bmp.WithMaxBufferBytes(len(small)-1))
	_, err := decoder.Next()
	var decodeError *bmp.DecodeError
	if !errors.As(err, &decodeError) || decodeError.Code != bmp.ErrFrameTooLarge {
		t.Fatalf("expected ErrFrameTooLarge, got %v", err)
	}
	if decodeError.Offset != 1 || decoder.MaxBufferBytes() != len(small)-1 {
		t.Fatalf("unexpected limit error offset=%d decoder limit=%d", decodeError.Offset, decoder.MaxBufferBytes())
	}

	accepted := bmp.NewDecoder(bytes.NewReader(small), bmp.WithMaxBufferBytes(len(small)))
	message, err := accepted.Next()
	if err != nil {
		t.Fatalf("frame exactly at configured limit should be accepted: %v", err)
	}
	if message.Type != bmp.TypeInitiation {
		t.Fatalf("unexpected type %s", message.Type)
	}
}

func TestConcurrentConnectionsDecodeRaceFree(t *testing.T) {
	stream, expectedCount := repeatedMixedStream(t, 4)
	frames := encodedMixedFrames(t)
	const routers = 16

	var wg sync.WaitGroup
	errCh := make(chan error, routers*2)
	for router := 0; router < routers; router++ {
		wg.Add(2)

		go func() {
			defer wg.Done()
			result := decodeAll(bytes.NewReader(stream))
			if result.Code != "" {
				errCh <- fmt.Errorf("router decode rejection %s at %d: %s", result.Code, result.Offset, result.Err)
				return
			}
			if len(result.Messages) != expectedCount {
				errCh <- fmt.Errorf("router decoded %d frames, want %d", len(result.Messages), expectedCount)
			}
		}()

		go func() {
			defer wg.Done()
			for iteration := 0; iteration < 100; iteration++ {
				for _, frame := range frames {
					if _, err := bmp.ParseMessage(frame); err != nil {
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
		t.Error(err)
	}
}

func TestDecodeReaderHelper(t *testing.T) {
	stream, count := repeatedMixedStream(t, 2)
	messages, err := bmp.DecodeReader(bytes.NewReader(stream))
	if err != nil {
		t.Fatal(err)
	}
	if len(messages) != count {
		t.Fatalf("DecodeReader returned %d messages, want %d", len(messages), count)
	}
}
