package chblock

import (
	"errors"
	"io"
)

// BlockStream reads a sequence of Native blocks from one underlying stream.
// The small read buffer is retained across blocks so bytes already read from
// the source but belonging to the next block are not lost. Each Next call
// gets a fresh per-block memory budget.
type BlockStream struct {
	q        *byteReader
	cfg      Config
	format   Format
	withInfo bool
}

// NewNativeBlockStream creates a stream for Native blocks without BlockInfo.
func NewNativeBlockStream(r io.Reader, opts ...Option) (*BlockStream, error) {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	return &BlockStream{q: newSharedByteReader(r, cfg), cfg: cfg, format: FormatNative}, nil
}

// NewNativeTCPBlockStream creates a stream for Native blocks with BlockInfo.
func NewNativeTCPBlockStream(r io.Reader, opts ...Option) (*BlockStream, error) {
	cfg, err := resolveConfig(opts)
	if err != nil {
		return nil, err
	}
	return &BlockStream{q: newSharedByteReader(r, cfg), cfg: cfg, format: FormatNativeTCP, withInfo: true}, nil
}

// Next decodes the next block. It returns io.EOF cleanly when the source ends
// at a block boundary. A truncated final block returns a *ProtocolError.
func (s *BlockStream) Next() (*Block, error) {
	if _, err := s.q.PeekByte(); err != nil {
		if errors.Is(err, io.EOF) {
			return nil, io.EOF
		}
		return nil, &ProtocolError{Code: CodeReader, Format: s.format, Offset: s.q.offset, Err: err, Message: "peeking next Native block"}
	}
	bud := newBudget(s.cfg.MemoryBudget)
	if err := bud.charge(int64(s.cfg.ReaderBufferSize)); err != nil {
		return nil, &ProtocolError{Code: CodeBudget, Format: s.format, Err: err, Message: "reader buffer exceeds per-block memory budget"}
	}
	d := &decoder{cfg: s.cfg, bud: bud, q: s.q, format: s.format}
	return d.decodeNative(s.withInfo)
}

// BytesRead returns the number of protocol bytes consumed through the shared
// reader, including bytes buffered for a future block.
func (s *BlockStream) BytesRead() int64 { return s.q.offset }
