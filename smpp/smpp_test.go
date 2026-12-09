package smpp_test

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"strings"
	"sync"
	"testing"

	"prescreen.local/ps-5199108a7a/smpp"
)

type oneByteReader struct {
	data []byte
	pos  int
}

func (r *oneByteReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	p[0] = r.data[r.pos]
	r.pos++
	return 1, nil
}

type chunkReader struct {
	data      []byte
	pos       int
	chunkSize int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	if r.chunkSize < n {
		n = r.chunkSize
	}
	if remaining := len(r.data) - r.pos; remaining < n {
		n = remaining
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func cString(value string) []byte {
	return append([]byte(value), 0)
}

func sampleMessage(command smpp.CommandID) *smpp.Message {
	return &smpp.Message{
		CommandID:             command,
		ServiceType:           "SMS",
		SourceAddressTON:      1,
		SourceAddressNPI:      1,
		SourceAddress:         "10086",
		DestinationAddressTON: 1,
		DestinationAddressNPI: 1,
		DestinationAddress:    "13800138000",
		ESMClass:              0x04,
		ProtocolID:            0,
		PriorityFlag:          0,
		ScheduleDeliveryTime:  "",
		ValidityPeriod:        "",
		RegisteredDelivery:    1,
		DataCoding:            0,
		DefaultMessageID:      0,
		ShortMessage:          []byte("Hello SMPP"),
		TLVs: []smpp.TLV{
			{Tag: 0x001E, Value: []byte("receipted-message")},
		},
	}
}

func mustEncodeMessage(t *testing.T, message *smpp.Message, sequence uint32) []byte {
	t.Helper()
	frame, err := smpp.EncodeMessage(message, sequence)
	if err != nil {
		t.Fatalf("EncodeMessage() error = %v", err)
	}
	return frame
}

func genericFrame(command smpp.CommandID, sequence uint32, body []byte) []byte {
	frame := make([]byte, smpp.HeaderSize+len(body))
	binary.BigEndian.PutUint32(frame[0:4], uint32(len(frame)))
	binary.BigEndian.PutUint32(frame[4:8], uint32(command))
	binary.BigEndian.PutUint32(frame[12:16], sequence)
	copy(frame[smpp.HeaderSize:], body)
	return frame
}

type rawSubmitSpec struct {
	commandID          smpp.CommandID
	sequence           uint32
	serviceType        []byte
	sourceTON          byte
	sourceNPI          byte
	sourceAddress      []byte
	destinationTON     byte
	destinationNPI     byte
	destinationAddress []byte
	esmClass           byte
	protocolID         byte
	priorityFlag       byte
	scheduleTime       []byte
	validityPeriod     []byte
	registeredDelivery byte
	dataCoding         byte
	defaultMessageID   byte
	smLengthOverride   int
	shortMessage       []byte
	tlvRegion          []byte
}

func validRawSubmitSpec() rawSubmitSpec {
	return rawSubmitSpec{
		commandID:          smpp.CommandSubmitSM,
		sequence:           7,
		serviceType:        cString("SMS"),
		sourceTON:          1,
		sourceNPI:          1,
		sourceAddress:      cString("10086"),
		destinationTON:     1,
		destinationNPI:     1,
		destinationAddress: cString("13800138000"),
		scheduleTime:       cString(""),
		validityPeriod:     cString(""),
		esmClass:           0x04,
		registeredDelivery: 1,
		dataCoding:         0,
		smLengthOverride:   -1,
		shortMessage:       []byte("Hello"),
	}
}

func (s rawSubmitSpec) frame() []byte {
	smLength := len(s.shortMessage)
	if s.smLengthOverride >= 0 {
		smLength = s.smLengthOverride
	}
	var body bytes.Buffer
	body.Write(s.serviceType)
	body.WriteByte(s.sourceTON)
	body.WriteByte(s.sourceNPI)
	body.Write(s.sourceAddress)
	body.WriteByte(s.destinationTON)
	body.WriteByte(s.destinationNPI)
	body.Write(s.destinationAddress)
	body.WriteByte(s.esmClass)
	body.WriteByte(s.protocolID)
	body.WriteByte(s.priorityFlag)
	body.Write(s.scheduleTime)
	body.Write(s.validityPeriod)
	body.WriteByte(s.registeredDelivery)
	body.WriteByte(s.dataCoding)
	body.WriteByte(s.defaultMessageID)
	body.WriteByte(byte(smLength))
	body.Write(s.shortMessage)
	body.Write(s.tlvRegion)

	frame := make([]byte, smpp.HeaderSize+body.Len())
	binary.BigEndian.PutUint32(frame[0:4], uint32(len(frame)))
	binary.BigEndian.PutUint32(frame[4:8], uint32(s.commandID))
	binary.BigEndian.PutUint32(frame[12:16], s.sequence)
	copy(frame[smpp.HeaderSize:], body.Bytes())
	return frame
}

func assertSampleMessage(t *testing.T, message *smpp.Message, command smpp.CommandID) {
	t.Helper()
	if message == nil {
		t.Fatal("Message is nil")
	}
	if message.CommandID != command {
		t.Fatalf("CommandID = %#x, want %#x", message.CommandID, command)
	}
	if message.ServiceType != "SMS" || message.SourceAddress != "10086" ||
		message.DestinationAddress != "13800138000" {
		t.Fatalf("unexpected strings: %+v", message)
	}
	if message.SourceAddressTON != 1 || message.SourceAddressNPI != 1 ||
		message.DestinationAddressTON != 1 || message.DestinationAddressNPI != 1 {
		t.Fatalf("unexpected address type/numbering fields: %+v", message)
	}
	if message.ESMClass != 0x04 || message.RegisteredDelivery != 1 || message.DataCoding != 0 {
		t.Fatalf("unexpected control fields: %+v", message)
	}
	if got := string(message.ShortMessage); got != "Hello SMPP" {
		t.Fatalf("ShortMessage = %q", got)
	}
	if len(message.TLVs) != 1 || message.TLVs[0].Tag != 0x001E ||
		string(message.TLVs[0].Value) != "receipted-message" {
		t.Fatalf("unexpected TLVs: %+v", message.TLVs)
	}
}

func TestSubmitAndDeliverRoundTrip(t *testing.T) {
	for _, command := range []smpp.CommandID{smpp.CommandSubmitSM, smpp.CommandDeliverSM} {
		t.Run(command.String(), func(t *testing.T) {
			message := sampleMessage(command)
			frame := mustEncodeMessage(t, message, 42)

			pdu, err := smpp.DecodePDU(frame)
			if err != nil {
				t.Fatalf("DecodePDU() error = %v", err)
			}
			if pdu.CommandID != command || pdu.SequenceNumber != 42 || pdu.CommandStatus != 0 {
				t.Fatalf("unexpected header: %+v", pdu.Header)
			}
			assertSampleMessage(t, pdu.Message, command)
			if !bytes.Equal(pdu.Raw, frame) {
				t.Fatal("PDU.Raw does not alias the complete input frame")
			}

			encoded, err := smpp.EncodePDU(pdu)
			if err != nil {
				t.Fatalf("EncodePDU(decoded) error = %v", err)
			}
			if !bytes.Equal(encoded, frame) {
				t.Fatalf("round-trip encoding differs:\nwant %x\n got %x", frame, encoded)
			}
		})
	}
}

func TestProtocolStringBoundaries(t *testing.T) {
	message := sampleMessage(smpp.CommandSubmitSM)
	message.TLVs = nil
	message.ServiceType = strings.Repeat("S", smpp.MaxServiceTypeLength-1)
	message.SourceAddress = strings.Repeat("1", smpp.MaxAddressLength-1)
	message.DestinationAddress = strings.Repeat("2", smpp.MaxAddressLength-1)
	message.ScheduleDeliveryTime = strings.Repeat("0", smpp.MaxTimeLength-1)
	message.ValidityPeriod = strings.Repeat("0", smpp.MaxTimeLength-1)

	frame := mustEncodeMessage(t, message, 1)
	pdu, err := smpp.DecodePDU(frame)
	if err != nil {
		t.Fatalf("boundary frame rejected: %v", err)
	}
	if len(pdu.Message.ServiceType) != smpp.MaxServiceTypeLength-1 ||
		len(pdu.Message.SourceAddress) != smpp.MaxAddressLength-1 ||
		len(pdu.Message.DestinationAddress) != smpp.MaxAddressLength-1 ||
		len(pdu.Message.ScheduleDeliveryTime) != smpp.MaxTimeLength-1 ||
		len(pdu.Message.ValidityPeriod) != smpp.MaxTimeLength-1 {
		t.Fatalf("boundary strings were truncated: %+v", pdu.Message)
	}
}

func TestStringLengthAndNULValidation(t *testing.T) {
	overlong := []struct {
		name   string
		mutate func(*rawSubmitSpec)
	}{
		{"service_type", func(s *rawSubmitSpec) { s.serviceType = cString(strings.Repeat("S", smpp.MaxServiceTypeLength)) }},
		{"source_addr", func(s *rawSubmitSpec) { s.sourceAddress = cString(strings.Repeat("1", smpp.MaxAddressLength)) }},
		{"destination_addr", func(s *rawSubmitSpec) { s.destinationAddress = cString(strings.Repeat("2", smpp.MaxAddressLength)) }},
		{"schedule_delivery_time", func(s *rawSubmitSpec) { s.scheduleTime = cString(strings.Repeat("0", smpp.MaxTimeLength)) }},
		{"validity_period", func(s *rawSubmitSpec) { s.validityPeriod = cString(strings.Repeat("0", smpp.MaxTimeLength)) }},
	}
	for _, tc := range overlong {
		t.Run("overlong/"+tc.name, func(t *testing.T) {
			spec := validRawSubmitSpec()
			tc.mutate(&spec)
			_, err := smpp.DecodePDU(spec.frame())
			if !errors.Is(err, smpp.ErrStringTooLong) {
				t.Fatalf("error = %v, want errors.Is ErrStringTooLong", err)
			}
		})
	}

	t.Run("missing_validity_nul_at_end_of_string_region", func(t *testing.T) {
		spec := validRawSubmitSpec()
		spec.validityPeriod = []byte("251210120000")
		spec.registeredDelivery = 1
		spec.dataCoding = 1
		spec.defaultMessageID = 1
		spec.smLengthOverride = 1
		spec.shortMessage = []byte("A")
		_, err := smpp.DecodePDU(spec.frame())
		if !errors.Is(err, smpp.ErrMissingNUL) {
			t.Fatalf("error = %v, want errors.Is ErrMissingNUL", err)
		}
	})

	t.Run("encoder_rejects_embedded_nul", func(t *testing.T) {
		message := sampleMessage(smpp.CommandSubmitSM)
		message.SourceAddress = "1008\x006"
		_, err := smpp.EncodeMessage(message, 1)
		if err == nil || !strings.Contains(err.Error(), "embedded NUL") {
			t.Fatalf("EncodeMessage() error = %v", err)
		}
	})
}

func TestHeaderLengthAndAllocationBounds(t *testing.T) {
	for _, length := range []uint32{0, 1, 15} {
		header := make([]byte, smpp.HeaderSize)
		binary.BigEndian.PutUint32(header[0:4], length)
		_, err := smpp.DecodePDU(header)
		if !errors.Is(err, smpp.ErrInvalidHeaderLength) {
			t.Fatalf("length=%d error=%v, want ErrInvalidHeaderLength", length, err)
		}
	}

	hugeLengths := []uint32{0x7fffffff, 0xffffffff, smpp.MaxFrameSize + 1}
	for _, length := range hugeLengths {
		header := make([]byte, smpp.HeaderSize)
		binary.BigEndian.PutUint32(header[0:4], length)
		if _, err := smpp.DecodePDU(header); !errors.Is(err, smpp.ErrFrameTooLarge) {
			t.Fatalf("DecodePDU length=%d error=%v, want ErrFrameTooLarge", length, err)
		}
		decoder := smpp.NewDecoder(bytes.NewReader(header))
		if _, err := decoder.ReadPDU(); !errors.Is(err, smpp.ErrFrameTooLarge) {
			t.Fatalf("Decoder length=%d error=%v, want ErrFrameTooLarge", length, err)
		}
	}

	header := make([]byte, smpp.HeaderSize)
	binary.BigEndian.PutUint32(header[0:4], smpp.MaxFrameSize)
	if _, err := smpp.ParseHeader(header); err != nil {
		t.Fatalf("ParseHeader(MaxFrameSize) error = %v", err)
	}
}

func TestShortMessageAndTLVConflicts(t *testing.T) {
	t.Run("sm_length_above_protocol_max", func(t *testing.T) {
		spec := validRawSubmitSpec()
		spec.smLengthOverride = 255
		spec.shortMessage = bytes.Repeat([]byte("x"), 255)
		_, err := smpp.DecodePDU(spec.frame())
		if !errors.Is(err, smpp.ErrInvalidShortMessage) {
			t.Fatalf("error = %v, want ErrInvalidShortMessage", err)
		}
	})

	t.Run("sm_length_exceeds_body", func(t *testing.T) {
		spec := validRawSubmitSpec()
		spec.smLengthOverride = 200
		spec.shortMessage = []byte("short")
		_, err := smpp.DecodePDU(spec.frame())
		if !errors.Is(err, smpp.ErrTruncatedBody) {
			t.Fatalf("error = %v, want ErrTruncatedBody", err)
		}
	})

	t.Run("tlv_length_overrun", func(t *testing.T) {
		spec := validRawSubmitSpec()
		spec.smLengthOverride = 0
		spec.shortMessage = nil
		spec.tlvRegion = []byte{0x00, 0x01, 0x00, 0x64, 0x41}
		_, err := smpp.DecodePDU(spec.frame())
		if !errors.Is(err, smpp.ErrTLVLength) {
			t.Fatalf("error = %v, want ErrTLVLength", err)
		}
	})

	t.Run("truncated_tlv_header", func(t *testing.T) {
		spec := validRawSubmitSpec()
		spec.smLengthOverride = 0
		spec.shortMessage = nil
		spec.tlvRegion = []byte{0x00, 0x01, 0x00}
		_, err := smpp.DecodePDU(spec.frame())
		if !errors.Is(err, smpp.ErrTLVTruncated) {
			t.Fatalf("error = %v, want ErrTLVTruncated", err)
		}
	})

	t.Run("message_payload_conflicts_with_sm_length", func(t *testing.T) {
		payloadTLV, err := smpp.EncodeTLV(smpp.TLV{
			Tag:   smpp.TagMessagePayload,
			Value: []byte("payload"),
		})
		if err != nil {
			t.Fatal(err)
		}
		spec := validRawSubmitSpec()
		spec.shortMessage = []byte("A")
		spec.smLengthOverride = 1
		spec.tlvRegion = payloadTLV
		_, err = smpp.DecodePDU(spec.frame())
		if !errors.Is(err, smpp.ErrPayloadConflict) {
			t.Fatalf("error = %v, want ErrPayloadConflict", err)
		}

		message := sampleMessage(smpp.CommandSubmitSM)
		message.ShortMessage = []byte("A")
		message.TLVs = []smpp.TLV{{Tag: smpp.TagMessagePayload, Value: []byte("payload")}}
		_, err = smpp.EncodeMessage(message, 1)
		if !errors.Is(err, smpp.ErrPayloadConflict) {
			t.Fatalf("EncodeMessage error = %v, want ErrPayloadConflict", err)
		}
	})

	t.Run("message_payload_with_zero_sm_length", func(t *testing.T) {
		message := sampleMessage(smpp.CommandDeliverSM)
		message.ShortMessage = nil
		message.TLVs = []smpp.TLV{{Tag: smpp.TagMessagePayload, Value: bytes.Repeat([]byte("p"), 1024)}}
		frame := mustEncodeMessage(t, message, 9)
		pdu, err := smpp.DecodePDU(frame)
		if err != nil {
			t.Fatalf("DecodePDU() error = %v", err)
		}
		if len(pdu.Message.ShortMessage) != 0 {
			t.Fatal("ShortMessage should be empty with message_payload")
		}
		payload, ok := smpp.FindTLV(pdu.Message.TLVs, smpp.TagMessagePayload)
		if !ok || len(payload.Value) != 1024 {
			t.Fatalf("message_payload TLV = %+v ok=%v", payload, ok)
		}
		encoded, err := smpp.EncodePDU(pdu)
		if err != nil {
			t.Fatal(err)
		}
		if !bytes.Equal(encoded, frame) {
			t.Fatal("message_payload frame did not round-trip exactly")
		}
	})
}

func TestStreamingChunkEquivalence(t *testing.T) {
	payloadMessage := sampleMessage(smpp.CommandSubmitSM)
	payloadMessage.ShortMessage = nil
	payloadMessage.TLVs = []smpp.TLV{{Tag: smpp.TagMessagePayload, Value: []byte("chunk-payload")}}

	frames := [][]byte{
		mustEncodeMessage(t, sampleMessage(smpp.CommandSubmitSM), 1),
		mustEncodeMessage(t, sampleMessage(smpp.CommandDeliverSM), 2),
		genericFrame(smpp.CommandEnquireLink, 3, nil),
		mustEncodeMessage(t, payloadMessage, 4),
	}
	stream := bytes.Join(frames, nil)

	t.Run("one_byte_reader", func(t *testing.T) {
		decoder := smpp.NewDecoder(&oneByteReader{data: stream})
		got := decodeAllPDUs(t, decoder)
		assertFramesMatch(t, got, frames)
	})

	for _, chunkSize := range []int{2, 3, 7, 16, 17, 64, 4096} {
		t.Run(fmt.Sprintf("reader_chunk_%d", chunkSize), func(t *testing.T) {
			decoder := smpp.NewDecoder(&chunkReader{data: stream, chunkSize: chunkSize})
			got := decodeAllPDUs(t, decoder)
			assertFramesMatch(t, got, frames)
		})
	}

	t.Run("incremental_one_byte_push", func(t *testing.T) {
		inc := smpp.NewIncrementalDecoder()
		var got []*smpp.PDU
		for i := 0; i < len(stream); i++ {
			pdus, err := inc.Push(stream[i : i+1])
			if err != nil {
				t.Fatalf("Push byte %d error = %v", i, err)
			}
			got = append(got, pdus...)
		}
		if inc.Buffered() != 0 {
			t.Fatalf("Buffered() = %d, want 0", inc.Buffered())
		}
		assertFramesMatch(t, got, frames)
	})

	t.Run("incremental_randomish_chunks", func(t *testing.T) {
		inc := smpp.NewIncrementalDecoder()
		var got []*smpp.PDU
		pos := 0
		step := 1
		for pos < len(stream) {
			end := pos + step
			if end > len(stream) {
				end = len(stream)
			}
			pdus, err := inc.Push(stream[pos:end])
			if err != nil {
				t.Fatalf("Push [%d:%d] error = %v", pos, end, err)
			}
			got = append(got, pdus...)
			pos = end
			step = (step*31 + 17) % 97
			if step == 0 {
				step = 1
			}
		}
		assertFramesMatch(t, got, frames)
	})
}

func decodeAllPDUs(t *testing.T, decoder *smpp.Decoder) []*smpp.PDU {
	t.Helper()
	var pdus []*smpp.PDU
	for {
		pdu, err := decoder.ReadPDU()
		if errors.Is(err, io.EOF) {
			return pdus
		}
		if err != nil {
			t.Fatalf("ReadPDU() error = %v", err)
		}
		pdus = append(pdus, pdu)
	}
}

func assertFramesMatch(t *testing.T, got []*smpp.PDU, wantFrames [][]byte) {
	t.Helper()
	if len(got) != len(wantFrames) {
		t.Fatalf("decoded %d PDUs, want %d", len(got), len(wantFrames))
	}
	for i, frame := range wantFrames {
		if !bytes.Equal(got[i].Raw, frame) {
			t.Fatalf("PDU %d raw bytes differ", i)
		}
		wantHeader := frame[:smpp.HeaderSize]
		if got[i].CommandID != smpp.CommandID(binary.BigEndian.Uint32(wantHeader[4:8])) ||
			got[i].SequenceNumber != binary.BigEndian.Uint32(wantHeader[12:16]) {
			t.Fatalf("PDU %d header mismatch: %+v", i, got[i].Header)
		}
	}
	if got[0].Message == nil || got[1].Message == nil || got[3].Message == nil {
		t.Fatal("expected SubmitSM/DeliverSM/message_payload messages to be decoded")
	}
	if got[2].Message != nil {
		t.Fatal("enquire_link should remain a generic PDU")
	}
}

func TestDecoderEOFAndTruncation(t *testing.T) {
	if _, err := smpp.NewDecoder(bytes.NewReader(nil)).ReadPDU(); !errors.Is(err, io.EOF) {
		t.Fatalf("empty reader error = %v, want io.EOF", err)
	}

	partialHeader := make([]byte, 10)
	if _, err := smpp.NewDecoder(bytes.NewReader(partialHeader)).ReadPDU(); !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("partial header error = %v, want io.ErrUnexpectedEOF", err)
	}

	frame := mustEncodeMessage(t, sampleMessage(smpp.CommandSubmitSM), 1)
	truncatedBody := frame[:len(frame)-7]
	_, err := smpp.NewDecoder(bytes.NewReader(truncatedBody)).ReadPDU()
	if !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("truncated body error = %v, want io.ErrUnexpectedEOF", err)
	}
}

func TestConcurrentDecodeEncodeAndWriter(t *testing.T) {
	frame := mustEncodeMessage(t, sampleMessage(smpp.CommandSubmitSM), 123)
	pdu, err := smpp.DecodePDU(frame)
	if err != nil {
		t.Fatal(err)
	}

	var writerBuffer bytes.Buffer
	writer := smpp.NewWriter(&writerBuffer)
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 32; goroutine++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for iteration := 0; iteration < 200; iteration++ {
				decoded, err := smpp.DecodePDU(frame)
				if err != nil {
					t.Errorf("DecodePDU: %v", err)
					return
				}
				if !bytes.Equal(decoded.Raw, frame) {
					t.Error("decoded raw frame mismatch")
					return
				}
				encoded, err := smpp.EncodePDU(pdu)
				if err != nil {
					t.Errorf("EncodePDU: %v", err)
					return
				}
				if !bytes.Equal(encoded, frame) {
					t.Error("concurrent encoding mismatch")
					return
				}
				if err := writer.WritePDU(pdu); err != nil {
					t.Errorf("Writer.WritePDU: %v", err)
					return
				}
			}
		}(goroutine)
	}
	wg.Wait()

	stream := writerBuffer.Bytes()
	if len(stream) != 32*200*len(frame) {
		t.Fatalf("writer stream length=%d, want %d", len(stream), 32*200*len(frame))
	}
	decoder := smpp.NewDecoder(bytes.NewReader(stream))
	count := 0
	for {
		_, err := decoder.ReadPDU()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatalf("decode concurrent writer stream: %v", err)
		}
		count++
	}
	if count != 6400 {
		t.Fatalf("decoded %d frames from writer stream, want 6400", count)
	}
}

func TestIncrementalDecoderRejectsBadFrameAndKeepsEarlierOutput(t *testing.T) {
	good := mustEncodeMessage(t, sampleMessage(smpp.CommandSubmitSM), 1)
	bad := make([]byte, smpp.HeaderSize)
	binary.BigEndian.PutUint32(bad[0:4], 15)
	inc := smpp.NewIncrementalDecoder()
	pdus, err := inc.Push(append(append([]byte{}, good...), bad...))
	if err == nil || !errors.Is(err, smpp.ErrInvalidHeaderLength) {
		t.Fatalf("Push error = %v", err)
	}
	if len(pdus) != 1 || !bytes.Equal(pdus[0].Raw, good) {
		t.Fatalf("earlier complete frame not returned before error: %d pdus", len(pdus))
	}
	if inc.Buffered() != 0 {
		t.Fatal("decoder should reset after fatal framing error")
	}
}
