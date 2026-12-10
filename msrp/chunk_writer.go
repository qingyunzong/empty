package msrp

import "io"

type ChunkWriter struct {
	writer        io.Writer
	transactionID string
	messageID     string
	headers       []Header
	total         int
	chunkSize     int
	written       int
	closed        bool
}

func NewChunkWriter(writer io.Writer, transactionID, messageID string, total, chunkSize int, headers []Header) (*ChunkWriter, error) {
	if writer == nil || !validTransactionID(transactionID) || messageID == "" {
		return nil, ErrInvalidFrame
	}
	if total < 0 || chunkSize <= 0 {
		return nil, ErrInvalidFrame
	}
	if total > MaxSessionMemory {
		return nil, ErrBodyTooLarge
	}
	for _, header := range headers {
		if equalFold(header.Name, "Message-ID") || equalFold(header.Name, "Byte-Range") {
			return nil, ErrInvalidHeader
		}
	}
	return &ChunkWriter{
		writer:        writer,
		transactionID: transactionID,
		messageID:     messageID,
		headers:       append([]Header(nil), headers...),
		total:         total,
		chunkSize:     chunkSize,
	}, nil
}

func (w *ChunkWriter) Write(data []byte) (int, error) {
	if w.closed {
		return 0, ErrInvalidFrame
	}
	remaining := len(data)
	if w.written+remaining > w.total {
		return 0, ErrChunkTooLarge
	}
	offset := 0
	for remaining > 0 {
		availableInChunk := w.chunkSize - (w.written % w.chunkSize)
		if w.written%w.chunkSize == 0 {
			availableInChunk = w.chunkSize
		}
		size := remaining
		if size > availableInChunk {
			size = availableInChunk
		}
		start := w.written + 1
		end := w.written + size
		isFinal := w.written+size == w.total
		flag := byte('+')
		if isFinal {
			flag = '$'
		}
		headers := append([]Header{{Name: "Message-ID", Value: w.messageID}}, w.headers...)
		frame := &Frame{
			TransactionID: w.transactionID,
			Method:        "SEND",
			Status:        -1,
			Headers:       headers,
			ByteRange:     &ByteRange{Start: start, End: end, Total: w.total},
			Body:          data[offset : offset+size],
			EndFlag:       flag,
		}
		if err := WriteFrame(w.writer, frame); err != nil {
			return offset, err
		}
		w.written += size
		offset += size
		remaining -= size
	}
	return len(data), nil
}

func (w *ChunkWriter) Close() error {
	if w.closed {
		return ErrInvalidFrame
	}
	w.closed = true
	if w.written == w.total {
		return nil
	}
	frame := &Frame{
		TransactionID: w.transactionID,
		Method:        "SEND",
		Status:        -1,
		Headers:       []Header{{Name: "Message-ID", Value: w.messageID}},
		ByteRange:     &ByteRange{Start: 1, End: 0, Total: 0},
		EndFlag:       '#',
	}
	return WriteFrame(w.writer, frame)
}

func (w *ChunkWriter) Written() int {
	return w.written
}
