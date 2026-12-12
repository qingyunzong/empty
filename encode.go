package tracebatch

import (
	"bufio"
	"encoding/binary"
	"fmt"
	"io"
	"math"
	"unicode/utf8"
)

// Encode serializes one batch into the canonical wire format.
func Encode(batch *Batch, options ...Option) ([]byte, error) {
	return AppendBatch(nil, batch, options...)
}

// EncodeTo serializes one batch to w using bounded buffering.
func EncodeTo(w io.Writer, batch *Batch, options ...Option) error {
	if w == nil {
		return decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "writer", "nil writer")
	}
	return NewEncoder(w, options...).EncodeBatch(batch)
}

// AppendBatch appends the canonical encoding of batch to dst.
func AppendBatch(dst []byte, batch *Batch, options ...Option) ([]byte, error) {
	if batch == nil {
		return nil, decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "", "nil batch")
	}
	normalized := normalizeOptions(options)
	if uint64(len(batch.Spans)) > uint64(normalized.MaxSpans) || uint64(len(batch.Spans)) > math.MaxUint32 {
		return nil, decodeError(
			ErrSpanCountTooLarge, CodeSpanCountTooLarge, -1, -1, "batch.count",
			fmt.Sprintf("count %d exceeds limit %d", len(batch.Spans), normalized.MaxSpans),
		)
	}
	dst = appendBatchHeader(dst, uint32(len(batch.Spans)))
	for index := range batch.Spans {
		var err error
		dst, err = appendSpan(dst, &batch.Spans[index], normalized, index)
		if err != nil {
			return nil, err
		}
	}
	return dst, nil
}

// AppendSpan appends one canonical span record to dst.
func AppendSpan(dst []byte, span *Span, options ...Option) ([]byte, error) {
	return appendSpan(dst, span, normalizeOptions(options), -1)
}

// Encoder writes batch or span records to an io.Writer.
type Encoder struct {
	writer     io.Writer
	buffered   *bufio.Writer
	options    Options
	spanBuffer []byte
}

// NewEncoder creates a streaming encoder. The internal write buffer is bounded.
func NewEncoder(writer io.Writer, options ...Option) *Encoder {
	normalized := normalizeOptions(options)
	return &Encoder{
		writer:   writer,
		buffered: bufio.NewWriterSize(writer, DefaultReadBufferSize),
		options:  normalized,
	}
}

// EncodeBatch writes a batch header followed by every span and flushes.
func (e *Encoder) EncodeBatch(batch *Batch) error {
	if batch == nil {
		return decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "", "nil batch")
	}
	if e.writer == nil {
		return decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "writer", "nil writer")
	}
	if uint64(len(batch.Spans)) > uint64(e.options.MaxSpans) || uint64(len(batch.Spans)) > math.MaxUint32 {
		return decodeError(
			ErrSpanCountTooLarge, CodeSpanCountTooLarge, -1, -1, "batch.count",
			fmt.Sprintf("count %d exceeds limit %d", len(batch.Spans), e.options.MaxSpans),
		)
	}
	header := batchHeaderBytes(uint32(len(batch.Spans)))
	if _, err := e.buffered.Write(header[:]); err != nil {
		return fmt.Errorf("tracebatch: write batch header: %w", err)
	}
	for index := range batch.Spans {
		var err error
		e.spanBuffer, err = appendSpan(e.spanBuffer[:0], &batch.Spans[index], e.options, index)
		if err != nil {
			return err
		}
		if _, err := e.buffered.Write(e.spanBuffer); err != nil {
			return fmt.Errorf("tracebatch: write span %d: %w", index, err)
		}
	}
	if err := e.buffered.Flush(); err != nil {
		return fmt.Errorf("tracebatch: flush batch: %w", err)
	}
	return nil
}

// EncodeSpan writes one span record without a batch header. It is useful when a
// caller owns the framing lifecycle and wants to write records incrementally.
func (e *Encoder) EncodeSpan(span *Span) error {
	if e.writer == nil {
		return decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "writer", "nil writer")
	}
	var err error
	e.spanBuffer, err = appendSpan(e.spanBuffer[:0], span, e.options, -1)
	if err != nil {
		return err
	}
	if _, err := e.buffered.Write(e.spanBuffer); err != nil {
		return fmt.Errorf("tracebatch: write span: %w", err)
	}
	return nil
}

// Flush flushes the bounded internal write buffer.
func (e *Encoder) Flush() error {
	if e.writer == nil {
		return decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, -1, "writer", "nil writer")
	}
	return e.buffered.Flush()
}

func batchHeaderBytes(count uint32) [batchHeaderSize]byte {
	var header [batchHeaderSize]byte
	header[0] = Magic0
	header[1] = Magic1
	header[2] = Magic2
	header[3] = Magic3
	header[4] = ProtocolVersion
	// header[5] is flags and remains zero.
	binary.LittleEndian.PutUint32(header[6:10], count)
	return header
}

func appendBatchHeader(dst []byte, count uint32) []byte {
	header := batchHeaderBytes(count)
	return append(dst, header[:]...)
}

func appendSpan(dst []byte, span *Span, options Options, spanIndex int) ([]byte, error) {
	if span == nil {
		return nil, decodeError(ErrInvalidArgument, CodeInvalidArgument, -1, spanIndex, "span", "nil span")
	}
	if uint64(len(span.Name)) > math.MaxUint32 || uint64(len(span.Attributes)) > math.MaxUint32 {
		return nil, decodeError(ErrLengthOutOfRange, CodeLengthOutOfRange, -1, spanIndex, "span",
			"wire length or attribute count exceeds uint32 range")
	}
	if len(span.Name) > options.MaxNameLength {
		return nil, lengthError(ErrFieldTooLong, CodeFieldTooLong, -1, spanIndex, "span.name",
			len(span.Name), options.MaxNameLength)
	}
	if !utf8.ValidString(span.Name) {
		return nil, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, -1, spanIndex, "span.name", "name is not valid UTF-8")
	}
	if len(span.Attributes) > options.MaxAttributesPerSpan {
		return nil, decodeError(
			ErrAttributeCountLarge, CodeAttributeCountLarge, -1, spanIndex, "span.attributes",
			fmt.Sprintf("attribute count %d exceeds limit %d", len(span.Attributes), options.MaxAttributesPerSpan),
		)
	}

	payloadBytes := len(span.Name)
	for attributeIndex := range span.Attributes {
		attribute := &span.Attributes[attributeIndex]
		if len(attribute.Key) > options.MaxAttributeKeyLength {
			return nil, lengthError(ErrFieldTooLong, CodeFieldTooLong, -1, spanIndex, "attribute.key",
				len(attribute.Key), options.MaxAttributeKeyLength)
		}
		if !utf8.ValidString(attribute.Key) {
			return nil, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, -1, spanIndex, "attribute.key", "key is not valid UTF-8")
		}
		payloadBytes += len(attribute.Key)

		switch attribute.Value.Type {
		case ValueString:
			if len(attribute.Value.String) > options.MaxAttributeValueLength {
				return nil, lengthError(ErrFieldTooLong, CodeFieldTooLong, -1, spanIndex, "attribute.value",
					len(attribute.Value.String), options.MaxAttributeValueLength)
			}
			if !utf8.ValidString(attribute.Value.String) {
				return nil, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, -1, spanIndex, "attribute.value", "string value is not valid UTF-8")
			}
			payloadBytes += len(attribute.Value.String)
		case ValueBytes:
			if len(attribute.Value.Bytes) > options.MaxAttributeValueLength {
				return nil, lengthError(ErrFieldTooLong, CodeFieldTooLong, -1, spanIndex, "attribute.value",
					len(attribute.Value.Bytes), options.MaxAttributeValueLength)
			}
			payloadBytes += len(attribute.Value.Bytes)
		case ValueInt64, ValueFloat64, ValueBool:
		default:
			return nil, decodeError(ErrInvalidEncoding, CodeInvalidEncoding, -1, spanIndex, "attribute.value.type",
				fmt.Sprintf("unsupported value type %d", attribute.Value.Type))
		}

		if payloadBytes > options.MaxSpanPayloadBytes {
			return nil, decodeError(
				ErrFieldTooLong, CodeFieldTooLong, -1, spanIndex, "span.payload",
				fmt.Sprintf("declared payload %d bytes exceeds limit %d", payloadBytes, options.MaxSpanPayloadBytes),
			)
		}
	}

	var header [spanHeaderSize]byte
	copy(header[0:16], span.TraceID[:])
	binary.LittleEndian.PutUint64(header[16:24], uint64(span.SpanID))
	binary.LittleEndian.PutUint64(header[24:32], uint64(span.ParentSpanID))
	binary.LittleEndian.PutUint64(header[32:40], span.StartTime)
	binary.LittleEndian.PutUint64(header[40:48], span.EndTime)
	binary.LittleEndian.PutUint32(header[48:52], uint32(len(span.Name)))
	binary.LittleEndian.PutUint32(header[52:56], uint32(len(span.Attributes)))

	dst = append(dst, header[:]...)
	dst = append(dst, span.Name...)
	for attributeIndex := range span.Attributes {
		dst = appendAttribute(dst, &span.Attributes[attributeIndex])
	}
	return dst, nil
}

func appendAttribute(dst []byte, attribute *Attribute) []byte {
	var length [4]byte
	var fixed [8]byte
	binary.LittleEndian.PutUint32(length[:], uint32(len(attribute.Key)))
	dst = append(dst, length[:]...)
	dst = append(dst, attribute.Key...)
	dst = append(dst, byte(attribute.Value.Type))

	switch attribute.Value.Type {
	case ValueString:
		binary.LittleEndian.PutUint32(length[:], uint32(len(attribute.Value.String)))
		dst = append(dst, length[:]...)
		dst = append(dst, attribute.Value.String...)
	case ValueInt64:
		binary.LittleEndian.PutUint64(fixed[:], uint64(attribute.Value.Int64))
		dst = append(dst, fixed[:]...)
	case ValueFloat64:
		binary.LittleEndian.PutUint64(fixed[:], math.Float64bits(attribute.Value.Float64))
		dst = append(dst, fixed[:]...)
	case ValueBool:
		if attribute.Value.Bool {
			dst = append(dst, 1)
		} else {
			dst = append(dst, 0)
		}
	case ValueBytes:
		binary.LittleEndian.PutUint32(length[:], uint32(len(attribute.Value.Bytes)))
		dst = append(dst, length[:]...)
		dst = append(dst, attribute.Value.Bytes...)
	}
	return dst
}

func lengthError(kind error, code ErrorCode, offset int64, spanIndex int, field string, length, limit int) *DecodeError {
	return decodeError(kind, code, offset, spanIndex, field,
		fmt.Sprintf("length %d exceeds limit %d", length, limit))
}
