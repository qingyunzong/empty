package sbe

import "io"

// StreamWriter writes encoded SBE frames to an io.Writer while reusing one
// output buffer. It is safe for one goroutine; create one per writer/goroutine
// or synchronize access.
type StreamWriter struct {
	writer io.Writer
	buf    []byte
}

// NewStreamWriter creates a streaming frame writer.
func NewStreamWriter(writer io.Writer) *StreamWriter {
	return &StreamWriter{writer: writer}
}

// WriteMarket encodes and writes one MarketSnapshot frame.
func (w *StreamWriter) WriteMarket(snapshot *MarketSnapshot) error {
	size, err := MarketEncodedSize(snapshot)
	if err != nil {
		return err
	}
	if cap(w.buf) < size {
		w.buf = make([]byte, 0, size)
	}
	frame := w.buf[:size]
	if err := EncodeMarket(frame, snapshot); err != nil {
		return err
	}
	return writeAll(w.writer, frame)
}

// WriteNode encodes and writes one schema-shaped generic node.
func (w *StreamWriter) WriteNode(schema *Schema, templateID uint16, node *Node) error {
	frame, err := AppendNode(w.buf, schema, templateID, node)
	if err != nil {
		return err
	}
	w.buf = frame
	return writeAll(w.writer, frame)
}

// WriteRaw writes an already encoded frame without copying it into the reuse
// buffer.
func (w *StreamWriter) WriteRaw(frame []byte) error {
	return writeAll(w.writer, frame)
}

func writeAll(writer io.Writer, payload []byte) error {
	for len(payload) > 0 {
		n, err := writer.Write(payload)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		payload = payload[n:]
	}
	return nil
}
