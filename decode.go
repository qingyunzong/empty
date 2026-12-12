package tracebatch

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"unicode/utf8"
)

// Decode decodes one complete batch from data and requires all bytes to belong
// to that batch. It uses the same parser and validation as the streaming
// Decoder but preallocates the result after a minimum-size sanity check.
// For concatenated batches or an io.Reader stream use Decoder.
func Decode(data []byte, options ...Option) (*Batch, error) {
	normalized := normalizeOptions(options)
	reader := bytes.NewReader(data)
	stream := &byteStreamReader{reader: reader}
	count, err := readBatchHeader(stream, normalized)
	if err != nil {
		if errors.Is(err, io.EOF) {
			return nil, decodeError(ErrTruncated, CodeTruncated, stream.offset, -1, "batch.header", "missing batch header")
		}
		return nil, err
	}

	minimumSize := uint64(batchHeaderSize) + uint64(count)*uint64(spanHeaderSize)
	if uint64(len(data)) < minimumSize {
		return nil, decodeError(
			ErrTruncated, CodeTruncated, int64(len(data)), -1, "batch",
			fmt.Sprintf("batch requires at least %d bytes for %d span headers, got %d", minimumSize, count, len(data)),
		)
	}

	spans := make([]Span, int(count))
	var validator *graphValidator
	if normalized.ValidateSemantics {
		validator = newGraphValidator(int(count))
	}
	for index := uint32(0); index < count; index++ {
		span, startOffset, decodeErr := decodeSpan(stream, normalized, int(index))
		if decodeErr != nil {
			return nil, decodeErr
		}
		if validator != nil {
			if validateErr := validator.observe(int(index), startOffset, span); validateErr != nil {
				return nil, validateErr
			}
		}
		spans[index] = span
	}

	if remaining := reader.Len(); remaining != 0 {
		offset := int64(len(data) - remaining)
		return nil, decodeError(
			ErrTrailingData, CodeTrailingData, offset, -1, "batch",
			fmt.Sprintf("%d trailing bytes after complete batch", remaining),
		)
	}
	return &Batch{Spans: spans}, nil
}

// DecodeBatch decodes one batch from r. The reader may deliver bytes in any
// chunk sizes; the parser never assumes a Read fills its buffer.
func DecodeBatch(r io.Reader, options ...Option) (*Batch, error) {
	return NewDecoder(r, options...).DecodeBatch()
}

// DecodeAll decodes zero or more concatenated batches until clean EOF.
func DecodeAll(r io.Reader, options ...Option) ([]*Batch, error) {
	decoder := NewDecoder(r, options...)
	batches := make([]*Batch, 0)
	for {
		batch, err := decoder.NextBatch()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			return nil, err
		}
		batches = append(batches, batch)
	}
	return batches, nil
}

// SpanCallback receives decoded spans from StreamSpans.
type SpanCallback func(Span) error

// StreamSpans decodes every concatenated batch and invokes emit for each span
// in wire order. It does not retain the decoded batch. Returning ErrStop stops
// iteration successfully; any other callback error aborts decoding.
func StreamSpans(r io.Reader, emit SpanCallback, options ...Option) (*Stats, error) {
	if emit == nil {
		return nil, decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "emit", "nil callback")
	}
	decoder := NewDecoder(r, options...)
	stats := &Stats{}
	for {
		_, err := decoder.decodeBatch(func(span Span) error {
			stats.Spans++
			return emit(span)
		})
		if errors.Is(err, io.EOF) {
			break
		}
		if errors.Is(err, ErrStop) {
			stats.BytesRead = decoder.stream.offset
			return stats, nil
		}
		if err != nil {
			if decoder.stream != nil {
				stats.BytesRead = decoder.stream.offset
			}
			return stats, err
		}
		stats.Batches++
		stats.BytesRead = decoder.stream.offset
	}
	if decoder.stream != nil {
		stats.BytesRead = decoder.stream.offset
	}
	return stats, nil
}

// Decoder is a stateful streaming batch decoder.
type Decoder struct {
	reader  io.Reader
	options Options
	stream  *byteStreamReader
	next    *spanIterator
}

type spanIterator struct {
	index     uint32
	remaining uint32
	validator *graphValidator
}

// NewDecoder creates a decoder for r.
func NewDecoder(r io.Reader, options ...Option) *Decoder {
	return &Decoder{
		reader:  r,
		options: normalizeOptions(options),
	}
}

// DecodeBatch reads and validates exactly one required batch. A clean EOF at
// the batch header is reported as ErrTruncated because a batch was expected.
func (d *Decoder) DecodeBatch() (*Batch, error) {
	batch, err := d.decodeBatch(nil)
	if errors.Is(err, io.EOF) {
		offset := int64(-1)
		if d.stream != nil {
			offset = d.stream.offset
		}
		return nil, decodeError(ErrTruncated, CodeTruncated, offset, -1, "batch.header", "missing batch header")
	}
	return batch, err
}

// NextBatch reads one batch from a concatenated stream. A clean EOF before a
// header returns io.EOF so callers can terminate a multi-batch stream.
func (d *Decoder) NextBatch() (*Batch, error) {
	return d.decodeBatch(nil)
}

// ForEachSpan decodes one required batch and calls emit for each span.
func (d *Decoder) ForEachSpan(emit SpanCallback) error {
	if emit == nil {
		return decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "emit", "nil callback")
	}
	_, err := d.decodeBatch(emit)
	if errors.Is(err, io.EOF) {
		return decodeError(ErrTruncated, CodeTruncated, d.streamOffset(), -1, "batch.header", "missing batch header")
	}
	if errors.Is(err, ErrStop) {
		return nil
	}
	return err
}

// NextSpan returns the next span from the stream. It transparently advances to
// the next concatenated batch after the current count is consumed. io.EOF is
// returned at clean end of stream; a partial header or record is an
// ErrTruncated error.
func (d *Decoder) NextSpan() (Span, error) {
	if d.reader == nil {
		return Span{}, decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "reader", "nil reader")
	}
	reader := d.byteReader()

	for d.next == nil || d.next.remaining == 0 {
		if d.next != nil && d.next.remaining == 0 {
			d.next = nil
		}
		count, err := readBatchHeader(reader, d.options)
		if err != nil {
			return Span{}, err
		}
		iterator := &spanIterator{remaining: count}
		if d.options.ValidateSemantics {
			iterator.validator = newGraphValidator(int(count))
		}
		d.next = iterator
	}

	iterator := d.next
	span, startOffset, err := decodeSpan(reader, d.options, int(iterator.index))
	if err != nil {
		return Span{}, err
	}
	if iterator.validator != nil {
		if err := iterator.validator.observe(int(iterator.index), startOffset, span); err != nil {
			return Span{}, err
		}
	}
	iterator.index++
	iterator.remaining--
	return span, nil
}

func (d *Decoder) streamOffset() int64 {
	if d.stream == nil {
		return -1
	}
	return d.stream.offset
}

func (d *Decoder) byteReader() *byteStreamReader {
	if d.stream == nil {
		d.stream = &byteStreamReader{reader: d.reader}
	}
	return d.stream
}

func (d *Decoder) decodeBatch(emit SpanCallback) (*Batch, error) {
	if d.reader == nil {
		return nil, decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "reader", "nil reader")
	}
	reader := d.byteReader()
	count, err := readBatchHeader(reader, d.options)
	if err != nil {
		return nil, err
	}

	var batch *Batch
	if emit == nil {
		batch = &Batch{}
	}

	var validator *graphValidator
	if d.options.ValidateSemantics {
		validator = newGraphValidator(int(count))
	}

	for index := uint32(0); index < count; index++ {
		span, startOffset, err := decodeSpan(reader, d.options, int(index))
		if err != nil {
			return nil, err
		}
		if validator != nil {
			if err := validator.observe(int(index), startOffset, span); err != nil {
				return nil, err
			}
		}
		if emit != nil {
			if err := emit(span); err != nil {
				return nil, err
			}
			continue
		}
		batch.Spans = append(batch.Spans, span)
	}
	return batch, nil
}

type byteStreamReader struct {
	reader     io.Reader
	offset     int64
	spanHeader [spanHeaderSize]byte
	scratch4   [4]byte
	scratch8   [8]byte
	scratch1   [1]byte
}

func (r *byteStreamReader) readFull(p []byte, field string, spanIndex int) error {
	n, err := io.ReadFull(r.reader, p)
	r.offset += int64(n)
	if err == nil {
		return nil
	}
	if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
		return decodeError(
			ErrTruncated, CodeTruncated, r.offset, spanIndex, field,
			fmt.Sprintf("unexpected end after %d of %d bytes", n, len(p)),
		)
	}
	return decodeError(ErrReadFailed, CodeReadFailed, r.offset, spanIndex, field, err.Error())
}

func (r *byteStreamReader) readUint32(field string, spanIndex int) (uint32, error) {
	if err := r.readFull(r.scratch4[:], field, spanIndex); err != nil {
		return 0, err
	}
	return binary.LittleEndian.Uint32(r.scratch4[:]), nil
}

func (r *byteStreamReader) readUint64(field string, spanIndex int) (uint64, error) {
	if err := r.readFull(r.scratch8[:], field, spanIndex); err != nil {
		return 0, err
	}
	return binary.LittleEndian.Uint64(r.scratch8[:]), nil
}

func (r *byteStreamReader) readByte(field string, spanIndex int) (byte, error) {
	if err := r.readFull(r.scratch1[:], field, spanIndex); err != nil {
		return 0, err
	}
	return r.scratch1[0], nil
}

func (r *byteStreamReader) readBoundedBytes(length int, field string, spanIndex int) ([]byte, error) {
	buffer := make([]byte, length)
	if err := r.readFull(buffer, field, spanIndex); err != nil {
		return nil, err
	}
	return buffer, nil
}

func readBatchHeader(reader *byteStreamReader, options Options) (uint32, error) {
	startOffset := reader.offset
	var header [batchHeaderSize]byte
	n, err := io.ReadFull(reader.reader, header[:])
	reader.offset += int64(n)
	if err != nil {
		if errors.Is(err, io.EOF) && n == 0 {
			return 0, io.EOF
		}
		return 0, decodeError(
			ErrTruncated, CodeTruncated, reader.offset, -1, "batch.header",
			fmt.Sprintf("unexpected end after %d of %d header bytes", n, batchHeaderSize),
		)
	}

	if header[0] != Magic0 || header[1] != Magic1 || header[2] != Magic2 || header[3] != Magic3 {
		return 0, decodeError(ErrInvalidMagic, CodeInvalidMagic, startOffset, -1, "batch.magic",
			fmt.Sprintf("expected %q, got %q", []byte{Magic0, Magic1, Magic2, Magic3}, header[:4]))
	}
	if header[4] != ProtocolVersion {
		return 0, decodeError(ErrUnsupportedVersion, CodeUnsupportedVersion, startOffset+4, -1, "batch.version",
			fmt.Sprintf("unsupported version %d", header[4]))
	}
	if header[5] != 0 {
		return 0, decodeError(ErrInvalidFlags, CodeInvalidFlags, startOffset+5, -1, "batch.flags",
			fmt.Sprintf("unsupported flags 0x%02x", header[5]))
	}
	count := binary.LittleEndian.Uint32(header[6:10])
	if uint64(count) > uint64(options.MaxSpans) {
		return 0, decodeError(
			ErrSpanCountTooLarge, CodeSpanCountTooLarge, startOffset+6, -1, "batch.count",
			fmt.Sprintf("count %d exceeds limit %d", count, options.MaxSpans),
		)
	}
	return count, nil
}

func decodeSpan(reader *byteStreamReader, options Options, index int) (Span, int64, error) {
	startOffset := reader.offset
	if err := reader.readFull(reader.spanHeader[:], "span.header", index); err != nil {
		return Span{}, startOffset, err
	}
	header := reader.spanHeader[:]

	var span Span
	copy(span.TraceID[:], header[0:16])
	span.SpanID = SpanID(binary.LittleEndian.Uint64(header[16:24]))
	span.ParentSpanID = SpanID(binary.LittleEndian.Uint64(header[24:32]))
	span.StartTime = binary.LittleEndian.Uint64(header[32:40])
	span.EndTime = binary.LittleEndian.Uint64(header[40:48])
	nameLength := binary.LittleEndian.Uint32(header[48:52])
	attributeCount := binary.LittleEndian.Uint32(header[52:56])

	payloadBytes := 0
	if uint64(nameLength) > uint64(options.MaxNameLength) {
		return Span{}, startOffset, lengthError(ErrFieldTooLong, CodeFieldTooLong, reader.offset, index, "span.name",
			int(nameLength), options.MaxNameLength)
	}
	payloadBytes += int(nameLength)
	if payloadBytes > options.MaxSpanPayloadBytes {
		return Span{}, startOffset, decodeError(
			ErrFieldTooLong, CodeFieldTooLong, reader.offset, index, "span.payload",
			fmt.Sprintf("name payload %d exceeds limit %d", payloadBytes, options.MaxSpanPayloadBytes),
		)
	}

	nameBytes, err := reader.readBoundedBytes(int(nameLength), "span.name", index)
	if err != nil {
		return Span{}, startOffset, err
	}
	if !utf8.Valid(nameBytes) {
		return Span{}, startOffset, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, reader.offset, index, "span.name", "name is not valid UTF-8")
	}
	span.Name = string(nameBytes)

	if uint64(attributeCount) > uint64(options.MaxAttributesPerSpan) {
		return Span{}, startOffset, decodeError(
			ErrAttributeCountLarge, CodeAttributeCountLarge, reader.offset, index, "span.attributes",
			fmt.Sprintf("attribute count %d exceeds limit %d", attributeCount, options.MaxAttributesPerSpan),
		)
	}
	if attributeCount > 0 {
		span.Attributes = make([]Attribute, 0, minInt(int(attributeCount), 16))
	}

	for attributeIndex := 0; attributeIndex < int(attributeCount); attributeIndex++ {
		attribute, err := decodeAttribute(reader, options, index, &payloadBytes)
		if err != nil {
			return Span{}, startOffset, withAttributeIndex(err, attributeIndex)
		}
		span.Attributes = append(span.Attributes, attribute)
	}

	return span, startOffset, nil
}

func decodeAttribute(
	reader *byteStreamReader,
	options Options,
	spanIndex int,
	payloadBytes *int,
) (Attribute, error) {
	var attribute Attribute
	keyLength, err := reader.readUint32("attribute.key.length", spanIndex)
	if err != nil {
		return Attribute{}, err
	}
	if uint64(keyLength) > uint64(options.MaxAttributeKeyLength) {
		return Attribute{}, lengthError(ErrFieldTooLong, CodeFieldTooLong, reader.offset, spanIndex, "attribute.key",
			int(keyLength), options.MaxAttributeKeyLength)
	}
	*payloadBytes += int(keyLength)
	if *payloadBytes > options.MaxSpanPayloadBytes {
		return Attribute{}, payloadLimitError(reader.offset, spanIndex, *payloadBytes, options.MaxSpanPayloadBytes)
	}

	keyBytes, err := reader.readBoundedBytes(int(keyLength), "attribute.key", spanIndex)
	if err != nil {
		return Attribute{}, err
	}
	if !utf8.Valid(keyBytes) {
		return Attribute{}, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, reader.offset, spanIndex, "attribute.key", "key is not valid UTF-8")
	}

	typeByte, err := reader.readByte("attribute.value.type", spanIndex)
	if err != nil {
		return Attribute{}, err
	}
	valueType := ValueType(typeByte)
	attribute.Key = string(keyBytes)
	attribute.Value.Type = valueType

	switch valueType {
	case ValueString:
		valueLength, err := reader.readUint32("attribute.value.length", spanIndex)
		if err != nil {
			return Attribute{}, err
		}
		if uint64(valueLength) > uint64(options.MaxAttributeValueLength) {
			return Attribute{}, lengthError(ErrFieldTooLong, CodeFieldTooLong, reader.offset, spanIndex, "attribute.value",
				int(valueLength), options.MaxAttributeValueLength)
		}
		*payloadBytes += int(valueLength)
		if *payloadBytes > options.MaxSpanPayloadBytes {
			return Attribute{}, payloadLimitError(reader.offset, spanIndex, *payloadBytes, options.MaxSpanPayloadBytes)
		}
		valueBytes, err := reader.readBoundedBytes(int(valueLength), "attribute.value", spanIndex)
		if err != nil {
			return Attribute{}, err
		}
		if !utf8.Valid(valueBytes) {
			return Attribute{}, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, reader.offset, spanIndex, "attribute.value", "string value is not valid UTF-8")
		}
		attribute.Value.String = string(valueBytes)
	case ValueInt64:
		value, err := reader.readUint64("attribute.value", spanIndex)
		if err != nil {
			return Attribute{}, err
		}
		attribute.Value.Int64 = int64(value)
	case ValueFloat64:
		value, err := reader.readUint64("attribute.value", spanIndex)
		if err != nil {
			return Attribute{}, err
		}
		attribute.Value.Float64 = math.Float64frombits(value)
	case ValueBool:
		valueByte, err := reader.readByte("attribute.value", spanIndex)
		if err != nil {
			return Attribute{}, err
		}
		if valueByte > 1 {
			return Attribute{}, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, reader.offset, spanIndex, "attribute.value",
				fmt.Sprintf("invalid boolean byte 0x%02x", valueByte))
		}
		attribute.Value.Bool = valueByte == 1
	case ValueBytes:
		valueLength, err := reader.readUint32("attribute.value.length", spanIndex)
		if err != nil {
			return Attribute{}, err
		}
		if uint64(valueLength) > uint64(options.MaxAttributeValueLength) {
			return Attribute{}, lengthError(ErrFieldTooLong, CodeFieldTooLong, reader.offset, spanIndex, "attribute.value",
				int(valueLength), options.MaxAttributeValueLength)
		}
		*payloadBytes += int(valueLength)
		if *payloadBytes > options.MaxSpanPayloadBytes {
			return Attribute{}, payloadLimitError(reader.offset, spanIndex, *payloadBytes, options.MaxSpanPayloadBytes)
		}
		attribute.Value.Bytes, err = reader.readBoundedBytes(int(valueLength), "attribute.value", spanIndex)
		if err != nil {
			return Attribute{}, err
		}
	default:
		return Attribute{}, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, reader.offset, spanIndex, "attribute.value.type",
			fmt.Sprintf("unknown value type %d", valueType))
	}

	return attribute, nil
}

func withAttributeIndex(err error, attributeIndex int) error {
	var decodeErr *DecodeError
	if errors.As(err, &decodeErr) {
		decodeErr.AttributeIndex = attributeIndex
	}
	return err
}

func payloadLimitError(offset int64, spanIndex, payloadBytes, limit int) *DecodeError {
	return decodeError(ErrFieldTooLong, CodeFieldTooLong, offset, spanIndex, "span.payload",
		fmt.Sprintf("declared payload %d bytes exceeds limit %d", payloadBytes, limit))
}

func minInt(left, right int) int {
	if left < right {
		return left
	}
	return right
}
