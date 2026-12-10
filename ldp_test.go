package ldp

import (
	"bytes"
	"encoding/binary"
	"errors"
	"io"
	"math/rand"
	"sync"
	"testing"
)

type chunkReader struct {
	data []byte
	pos  int
	next func() int
}

var randomChunkRNG = rand.New(rand.NewSource(503699))

func randomChunkSize() int { return 1 + int(randomChunkRNG.Intn(19)) }

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	if r.next != nil {
		if chunk := r.next(); chunk > 0 && chunk < n {
			n = chunk
		}
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func encodeMust(t *testing.T, pdu *PDU) []byte {
	t.Helper()
	encoded, err := EncodePDU(pdu)
	if err != nil {
		t.Fatalf("EncodePDU failed: %v", err)
	}
	return encoded
}

func helloMessage(id uint32) *Message {
	return &Message{
		Type:      MessageHello,
		MessageID: id,
		TLVs: []TLV{
			{Type: TLVCommonHelloParameters, Value: []byte{0x00, 0x2d, 0xc0, 0x00}},
			{Type: TLVIPv4TransportAddress, Value: []byte{140, 3, 3, 3}},
			{Type: TLVConfigurationSequence, Value: binary.BigEndian.AppendUint32(nil, id)},
		},
	}
}

func keepAliveMessage(id uint32) *Message {
	return &Message{Type: MessageKeepAlive, MessageID: id}
}

func samplePDU() *PDU {
	return &PDU{
		Version:       Version1,
		LDPIdentifier: [4]byte{10, 0, 0, 1},
		LabelSpaceID:  0,
		Messages:      []*Message{helloMessage(1), keepAliveMessage(2)},
	}
}

type canonicalTLV struct {
	typ   uint16
	flags uint16
	value []byte
}

type canonicalMessage struct {
	pduIdentifier string
	pduSpace      uint16
	typ           uint16
	flags         uint16
	unknown       bool
	id            uint32
	tlvs          []canonicalTLV
}

func canonicalFromPDUs(t *testing.T, reader io.Reader) []canonicalMessage {
	t.Helper()
	pdus, err := DecodePDUs(reader)
	if err != nil {
		t.Fatalf("DecodePDUs failed: %v", err)
	}
	result := make([]canonicalMessage, 0)
	for _, pdu := range pdus {
		for _, message := range pdu.Messages {
			record := canonicalMessage{
				pduIdentifier: pdu.IdentifierString(),
				pduSpace:      pdu.LabelSpaceID,
				typ:           message.Type,
				flags:         message.TypeFlags,
				unknown:       message.Unknown,
				id:            message.MessageID,
			}
			for _, tlv := range message.TLVs {
				record.tlvs = append(record.tlvs, canonicalTLV{
					typ:   tlv.Type,
					flags: tlv.TypeFlags,
					value: append([]byte(nil), tlv.Value...),
				})
			}
			result = append(result, record)
		}
	}
	return result
}

func canonicalFromDecoder(t *testing.T, reader io.Reader) []canonicalMessage {
	t.Helper()
	decoder := NewDecoder(reader)
	result := make([]canonicalMessage, 0)
	for {
		message, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return result
		}
		if err != nil {
			t.Fatalf("Decoder.Next failed: %v", err)
		}
		record := canonicalMessage{
			typ:     message.Type,
			flags:   message.TypeFlags,
			unknown: message.Unknown,
			id:      message.MessageID,
		}
		for _, tlv := range message.TLVs {
			record.tlvs = append(record.tlvs, canonicalTLV{
				typ:   tlv.Type,
				flags: tlv.TypeFlags,
				value: append([]byte(nil), tlv.Value...),
			})
		}
		result = append(result, record)
	}
}

func buildEquivalenceStream(t *testing.T) ([]byte, int) {
	t.Helper()
	rng := rand.New(rand.NewSource(5036))
	var stream []byte
	messageCount := 0
	types := []uint16{MessageHello, MessageKeepAlive, MessageAddress, MessageLabelMapping}
	for pduIndex := 0; pduIndex < 24; pduIndex++ {
		pdu := &PDU{
			LDPIdentifier: [4]byte{10, 0, byte(pduIndex >> 8), byte(pduIndex)},
			LabelSpaceID:  uint16(pduIndex),
		}
		messageTotal := 1 + pduIndex%4
		for messageIndex := 0; messageIndex < messageTotal; messageIndex++ {
			id := uint32(pduIndex*100 + messageIndex + 1)
			message := &Message{
				Type:      types[(pduIndex+messageIndex)%len(types)],
				MessageID: id,
			}
			message.TLVs = append(message.TLVs, TLV{
				Type:  TLVConfigurationSequence,
				Value: binary.BigEndian.AppendUint32(nil, id),
			})
			if (pduIndex+messageIndex)%2 == 0 {
				message.TLVs = append(message.TLVs, TLV{
					Type:  TLVCommonHelloParameters,
					Value: []byte{byte(rng.Intn(256)), 45, 0xc0, 0x00},
				})
			}
			if message.Type == MessageAddress {
				message.TLVs = append(message.TLVs, TLV{
					Type:  TLVAddressList,
					Value: []byte{0x00, 0x01, 192, 168, byte(pduIndex), byte(messageIndex)},
				})
			}
			pdu.Messages = append(pdu.Messages, message)
			messageCount++
		}
		stream = append(stream, encodeMust(t, pdu)...)
	}
	return stream, messageCount
}

func TestGoldenRFC5036LayoutAndRoundTrip(t *testing.T) {
	encoded := encodeMust(t, samplePDU())
	want := []byte{
		0x00, 0x01, 0x00, 0x2e,
		0x0a, 0x00, 0x00, 0x01, 0x00, 0x00,
		0x01, 0x00, 0x00, 0x1c, 0x00, 0x00, 0x00, 0x01,
		0x04, 0x00, 0x00, 0x04, 0x00, 0x2d, 0xc0, 0x00,
		0x04, 0x01, 0x00, 0x04, 0x8c, 0x03, 0x03, 0x03,
		0x04, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01,
		0x02, 0x01, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02,
	}
	if !bytes.Equal(encoded, want) {
		t.Fatalf("encoded wire mismatch\n got: % x\nwant: % x", encoded, want)
	}

	pdu, err := ParsePDU(encoded)
	if err != nil {
		t.Fatalf("ParsePDU failed: %v", err)
	}
	if pdu.Version != Version1 || pdu.Length != 0x002e || pdu.IdentifierString() != "10.0.0.1:0" {
		t.Fatalf("unexpected PDU header: %+v", pdu)
	}
	if len(pdu.Messages) != 2 {
		t.Fatalf("expected 2 messages, got %d", len(pdu.Messages))
	}
	hello := pdu.Messages[0]
	if hello.Type != MessageHello || hello.TypeFlags != 0x0100 || hello.Length != 28 ||
		hello.MessageID != 1 || hello.WireSize() != 32 || len(hello.TLVs) != 3 {
		t.Fatalf("unexpected Hello message: %+v", hello)
	}
	if hello.TLVs[1].Type != TLVIPv4TransportAddress ||
		!bytes.Equal(hello.TLVs[1].Value, []byte{140, 3, 3, 3}) {
		t.Fatalf("bad IPv4 TLV: %+v", hello.TLVs[1])
	}
	keepalive := pdu.Messages[1]
	if keepalive.Type != MessageKeepAlive || keepalive.Length != 4 ||
		keepalive.MessageID != 2 || keepalive.WireSize() != 8 || len(keepalive.TLVs) != 0 {
		t.Fatalf("unexpected KeepAlive message: %+v", keepalive)
	}

	reencoded, err := EncodePDU(pdu)
	if err != nil {
		t.Fatalf("re-encode parsed PDU failed: %v", err)
	}
	if !bytes.Equal(reencoded, encoded) {
		t.Fatalf("round trip mismatch\n got: % x\nwant: % x", reencoded, encoded)
	}
}

func TestVendorCaptureLengthConvention(t *testing.T) {
	helloMessageBytes := []byte{
		0x01, 0x00, 0x00, 0x1c, 0x00, 0x00, 0x17, 0xbf,
		0x04, 0x00, 0x00, 0x04, 0x00, 0x2d, 0xc0, 0x00,
		0x04, 0x01, 0x00, 0x04, 0x8c, 0x03, 0x03, 0x03,
		0x04, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00,
	}
	pduBytes := []byte{0x00, 0x01, 0x00, 0x26, 0x0a, 0x00, 0x00, 0x01, 0x00, 0x00}
	pduBytes = append(pduBytes, helloMessageBytes...)
	pdu, err := ParsePDU(pduBytes)
	if err != nil {
		t.Fatalf("vendor Hello capture parse failed: %v", err)
	}
	message := pdu.Messages[0]
	if message.MessageID != 0x000017bf || message.Length != 28 || len(message.TLVs) != 3 {
		t.Fatalf("bad captured Hello: %+v", message)
	}
	if got := message.TLVs[1].Value; !bytes.Equal(got, []byte{140, 3, 3, 3}) {
		t.Fatalf("transport address = % x", got)
	}

	keepaliveBytes := []byte{0x02, 0x01, 0x00, 0x04, 0x00, 0x00, 0x2a, 0x08}
	keepalivePDU := []byte{0x00, 0x01, 0x00, 0x0e, 0x0a, 0x00, 0x00, 0x01, 0x00, 0x00}
	keepalivePDU = append(keepalivePDU, keepaliveBytes...)
	pdu, err = ParsePDU(keepalivePDU)
	if err != nil {
		t.Fatalf("vendor KeepAlive capture parse failed: %v", err)
	}
	if pdu.Messages[0].MessageID != 0x00002a08 || pdu.Messages[0].Length != 4 {
		t.Fatalf("bad captured KeepAlive: %+v", pdu.Messages[0])
	}
}

func TestArbitraryChunkingEquivalence(t *testing.T) {
	stream, wantCount := buildEquivalenceStream(t)
	want := canonicalFromDecoder(t, bytes.NewReader(stream))
	if len(want) != wantCount {
		t.Fatalf("canonical count = %d, want %d", len(want), wantCount)
	}
	wantPDUs := canonicalFromPDUs(t, bytes.NewReader(stream))
	if len(wantPDUs) != wantCount {
		t.Fatalf("PDU canonical count = %d, want %d", len(wantPDUs), wantCount)
	}

	readers := map[string]io.Reader{
		"one-byte":   &chunkReader{data: stream, next: func() int { return 1 }},
		"three-byte": &chunkReader{data: stream, next: func() int { return 3 }},
		"prime": &chunkReader{data: stream, next: func() int {
			return []int{1, 2, 3, 5, 7, 11, 13, 17}[int(rand.Int63n(8))]
		}},
		"random-small": &chunkReader{data: stream, next: randomChunkSize},
	}
	for name, reader := range readers {
		t.Run(name, func(t *testing.T) {
			got := canonicalFromDecoder(t, reader)
			if !canonicalEqual(got, want) {
				t.Fatalf("chunked decoder result differs from one-shot decoder")
			}
		})
	}

	for chunkSize := 1; chunkSize <= 40; chunkSize++ {
		reader := &chunkReader{data: stream, next: func() int { return chunkSize }}
		got := canonicalFromDecoder(t, reader)
		if !canonicalEqual(got, want) {
			t.Fatalf("fixed chunk size %d changed decoded messages", chunkSize)
		}
	}

	chunkedPDUs := canonicalFromPDUs(t, &chunkReader{
		data: stream,
		next: func() int { return 1 },
	})
	if !canonicalEqual(chunkedPDUs, wantPDUs) {
		t.Fatal("one-byte PDU reader result differs from byte-slice PDU parser")
	}
}

func canonicalEqual(a, b []canonicalMessage) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i].pduIdentifier != b[i].pduIdentifier ||
			a[i].pduSpace != b[i].pduSpace ||
			a[i].typ != b[i].typ ||
			a[i].flags != b[i].flags ||
			a[i].unknown != b[i].unknown ||
			a[i].id != b[i].id {
			return false
		}
		if len(a[i].tlvs) != len(b[i].tlvs) {
			return false
		}
		for j := range a[i].tlvs {
			if a[i].tlvs[j].typ != b[i].tlvs[j].typ ||
				a[i].tlvs[j].flags != b[i].tlvs[j].flags ||
				!bytes.Equal(a[i].tlvs[j].value, b[i].tlvs[j].value) {
				return false
			}
		}
	}
	return true
}

func TestLengthChainViolations(t *testing.T) {
	t.Run("message length crosses PDU", func(t *testing.T) {
		data := encodeMust(t, samplePDU())
		data[12] = 0x00
		data[13] = 100
		_, err := ParsePDU(data)
		if !errors.Is(err, ErrBadMessageLength) {
			t.Fatalf("expected ErrBadMessageLength, got %v", err)
		}
		var protocolErr *ProtocolError
		if !errors.As(err, &protocolErr) || protocolErr.Offset != 12 {
			t.Fatalf("unexpected structured error: %v", err)
		}
	})

	t.Run("PDU length too small", func(t *testing.T) {
		pdu := &PDU{
			LDPIdentifier: [4]byte{1, 2, 3, 4},
			Messages:      []*Message{keepAliveMessage(1), keepAliveMessage(2)},
		}
		data := encodeMust(t, pdu)
		if data[2] != 0x00 || data[3] != 22 {
			t.Fatalf("test setup expected PDU length 22, got % x", data[2:4])
		}
		data[3] = 20
		decoder := NewDecoder(bytes.NewReader(data))
		_, err := decoder.Next()
		if !errors.Is(err, ErrBadMessageLength) {
			t.Fatalf("expected ErrBadMessageLength, got %v", err)
		}
	})

	t.Run("PDU length too large with trailing filler", func(t *testing.T) {
		pdu := &PDU{
			LDPIdentifier: [4]byte{1, 2, 3, 4},
			Messages:      []*Message{keepAliveMessage(1), keepAliveMessage(2)},
		}
		data := append(encodeMust(t, pdu), 0x00, 0x00)
		data[3] = 24
		decoder := NewDecoder(bytes.NewReader(data))
		_, err := decoder.Next()
		if !errors.Is(err, ErrTruncated) {
			t.Fatalf("expected ErrTruncated, got %v", err)
		}
	})

	t.Run("bad version and short and trailing", func(t *testing.T) {
		data := encodeMust(t, samplePDU())
		badVersion := append([]byte(nil), data...)
		badVersion[1] = 2
		if _, err := ParsePDU(badVersion); !errors.Is(err, ErrBadVersion) {
			t.Fatalf("version error = %v", err)
		}
		if _, err := ParsePDU(data[:len(data)-3]); !errors.Is(err, ErrTruncated) {
			t.Fatalf("truncation error = %v", err)
		}
		trailing := append(append([]byte(nil), data...), 0x99)
		if _, err := ParsePDU(trailing); !errors.Is(err, ErrTrailingData) {
			t.Fatalf("trailing error = %v", err)
		}
		shortPDULength := []byte{0x00, 0x01, 0x00, 0x05, 0x00}
		if _, err := ParsePDU(shortPDULength); !errors.Is(err, ErrBadPDULength) {
			t.Fatalf("PDU minimum error = %v", err)
		}
	})
}

func TestUnknownMandatoryFlagsAreNotSilentlyIgnored(t *testing.T) {
	unknownMandatoryMessage := &PDU{
		LDPIdentifier: [4]byte{1, 2, 3, 4},
		Messages:      []*Message{{Type: 0x1234, MessageID: 7}},
	}
	data := encodeMust(t, unknownMandatoryMessage)
	_, err := ParsePDU(data)
	if !errors.Is(err, ErrUnknownMandatoryMessage) {
		t.Fatalf("expected unknown mandatory message error, got %v", err)
	}
	var protocolErr *ProtocolError
	if !errors.As(err, &protocolErr) || protocolErr.Type != 0x1234 || protocolErr.Offset != 10 {
		t.Fatalf("unexpected unknown message error: %v", err)
	}

	pdu, err := ParsePDU(data, WithUnknownPermissive())
	if err != nil {
		t.Fatalf("permissive parse failed: %v", err)
	}
	if pdu.Messages[0].Unknown || pdu.Messages[0].Type != 0x1234 || pdu.Messages[0].TypeFlags != 0x1234 {
		t.Fatalf("unknown mandatory message not preserved: %+v", pdu.Messages[0])
	}

	unknownOptional := &PDU{
		LDPIdentifier: [4]byte{1, 2, 3, 4},
		Messages:      []*Message{{Type: 0x1234, Unknown: true, MessageID: 8}},
	}
	pdu, err = ParsePDU(encodeMust(t, unknownOptional))
	if err != nil {
		t.Fatalf("U=1 unknown message should be accepted: %v", err)
	}
	message := pdu.Messages[0]
	if !message.Unknown || message.Type != 0x1234 || message.TypeFlags != 0x9234 {
		t.Fatalf("bad optional unknown message flags: %+v", message)
	}

	unknownMandatoryTLV := samplePDU()
	unknownMandatoryTLV.Messages[0].TLVs = append(unknownMandatoryTLV.Messages[0].TLVs,
		TLV{Type: 0x1234})
	_, err = ParsePDU(encodeMust(t, unknownMandatoryTLV))
	if !errors.Is(err, ErrUnknownMandatoryTLV) {
		t.Fatalf("expected unknown mandatory TLV error, got %v", err)
	}

	unknownOptionalTLV := samplePDU()
	unknownOptionalTLV.Messages[0].TLVs = append(unknownOptionalTLV.Messages[0].TLVs,
		TLV{Type: 0x1234, Unknown: true, Forward: true, Value: []byte{1, 2}})
	pdu, err = ParsePDU(encodeMust(t, unknownOptionalTLV))
	if err != nil {
		t.Fatalf("U=1 unknown TLV should be accepted: %v", err)
	}
	tlv := pdu.Messages[0].TLVs[3]
	if !tlv.Unknown || !tlv.Forward || tlv.Type != 0x1234 || tlv.TypeFlags != 0xd234 {
		t.Fatalf("bad optional unknown TLV: %+v", tlv)
	}

	badUnknownTLV := []byte{0x92, 0x34, 0x00, 0x0a, 0xaa, 0xbb}
	if _, err := ParseTLVs(badUnknownTLV); !errors.Is(err, ErrBadTLVLength) {
		t.Fatalf("unknown TLV length must still be bounded: %v", err)
	}
}

func TestNestedTLVBoundaries(t *testing.T) {
	innerOutOfBounds := []byte{0x02, 0x00, 0x00, 0x0a, 0xaa, 0xbb}
	outerSequence := append([]byte{0x01, 0x00, 0x00, byte(len(innerOutOfBounds))}, innerOutOfBounds...)
	outerTLVs, err := ParseTLVs(outerSequence)
	if err != nil {
		t.Fatalf("outer TLV parse failed: %v", err)
	}
	if len(outerTLVs) != 1 {
		t.Fatalf("expected one outer TLV, got %d", len(outerTLVs))
	}
	if _, err := ParseTLVs(outerTLVs[0].Value); !errors.Is(err, ErrBadTLVLength) {
		t.Fatalf("nested TLV crossing parent boundary = %v", err)
	}

	validInner := []byte{0x03, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01}
	validOuterSequence := append([]byte{0x01, 0x00, 0x00, byte(len(validInner))}, validInner...)
	nested, err := ParseTLVs(validOuterSequence, WithNestedTLVs(NestTLVTypes(TLVFEC)))
	if err != nil {
		t.Fatalf("nested TLV parse failed: %v", err)
	}
	if len(nested) != 1 || len(nested[0].Children) != 1 {
		t.Fatalf("expected one outer and one child, got %+v", nested)
	}
	child := nested[0].Children[0]
	if child.Type != TLVStatus || !bytes.Equal(child.Value, []byte{0, 0, 0, 1}) {
		t.Fatalf("bad nested child: %+v", child)
	}

	pdu := &PDU{
		LDPIdentifier: [4]byte{10, 0, 0, 1},
		Messages: []*Message{{
			Type:      MessageLabelMapping,
			MessageID: 9,
			TLVs: []TLV{{
				Type:  TLVFEC,
				Value: validInner,
			}},
		}},
	}
	parsed, err := ParsePDU(encodeMust(t, pdu), WithNestedTLVs(NestTLVTypes(TLVFEC)))
	if err != nil {
		t.Fatalf("end-to-end nested parse failed: %v", err)
	}
	if len(parsed.Messages[0].TLVs[0].Children) != 1 {
		t.Fatalf("end-to-end nested children missing: %+v", parsed.Messages[0].TLVs[0])
	}
}

func TestEncoderStreamAndWriter(t *testing.T) {
	var buffer bytes.Buffer
	encoder := NewEncoder(&buffer)
	if err := encoder.WritePDU(samplePDU()); err != nil {
		t.Fatalf("WritePDU failed: %v", err)
	}
	want := encodeMust(t, samplePDU())
	if !bytes.Equal(buffer.Bytes(), want) {
		t.Fatalf("stream encoder PDU mismatch\n got: % x\nwant: % x", buffer.Bytes(), want)
	}

	buffer.Reset()
	for _, message := range samplePDU().Messages {
		if err := encoder.WriteMessage(message); err != nil {
			t.Fatalf("WriteMessage failed: %v", err)
		}
	}
	var wantMessages bytes.Buffer
	for _, message := range samplePDU().Messages {
		encoded, err := EncodeMessage(message)
		if err != nil {
			t.Fatal(err)
		}
		wantMessages.Write(encoded)
	}
	if !bytes.Equal(buffer.Bytes(), wantMessages.Bytes()) {
		t.Fatalf("message stream mismatch\n got: % x\nwant: % x", buffer.Bytes(), wantMessages.Bytes())
	}
}

func TestConcurrentDecodersAndCodecs(t *testing.T) {
	stream, wantCount := buildEquivalenceStream(t)
	plainPDUs, err := ParsePDUs(stream)
	if err != nil {
		t.Fatalf("setup ParsePDUs: %v", err)
	}
	single := encodeMust(t, samplePDU())

	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 8; goroutine++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for iteration := 0; iteration < 20; iteration++ {
				reader := &chunkReader{data: stream, next: func() int { return 1 + (id+iteration)%7 }}
				decoder := NewDecoder(reader)
				count := 0
				for {
					message, nextErr := decoder.Next()
					if errors.Is(nextErr, io.EOF) {
						break
					}
					if nextErr != nil {
						t.Errorf("goroutine %d iteration %d decode: %v", id, iteration, nextErr)
						return
					}
					if message == nil || message.MessageID == 0 {
						t.Errorf("goroutine %d returned invalid message", id)
						return
					}
					count++
				}
				if count != wantCount {
					t.Errorf("goroutine %d count = %d, want %d", id, count, wantCount)
					return
				}

				pdus, parseErr := ParsePDUs(stream)
				if parseErr != nil || len(pdus) != len(plainPDUs) {
					t.Errorf("concurrent ParsePDUs: %v len=%d", parseErr, len(pdus))
					return
				}
				if _, encodeErr := EncodePDU(pdus[0]); encodeErr != nil {
					t.Errorf("concurrent EncodePDU: %v", encodeErr)
					return
				}
				if _, parseErr := ParsePDU(single); parseErr != nil {
					t.Errorf("concurrent ParsePDU single: %v", parseErr)
					return
				}
				var output bytes.Buffer
				streamEncoder := NewEncoder(&output)
				if encodeErr := streamEncoder.WritePDU(plainPDUs[0]); encodeErr != nil {
					t.Errorf("concurrent stream encoder: %v", encodeErr)
					return
				}
			}
		}(goroutine)
	}
	wg.Wait()
}

func TestDecoderBufferIsBoundedByProtocolFrame(t *testing.T) {
	stream, expectedCount := buildBenchStream(500)
	decoder := NewDecoder(bytes.NewReader(stream))
	count := 0
	for {
		_, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatalf("decode bench stream: %v", err)
		}
		count++
	}
	if count != expectedCount {
		t.Fatalf("decoded %d messages", count)
	}
	if capacity := cap(decoder.buffer); capacity > MaxPDUFrameSize {
		t.Fatalf("decoder buffer capacity %d exceeds protocol bound %d", capacity, MaxPDUFrameSize)
	}
}
