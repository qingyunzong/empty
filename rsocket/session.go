package rsocket

// Session combines the bounded TCP byte-stream decoder and fragment reassembler
// for one RSocket connection. A proxy can create one Session per downstream or
// upstream connection and call Feed from its read loop.
type Session struct {
	Decoder     *Decoder
	Reassembler *Reassembler
}

// NewSession creates a connection session with the supplied configuration.
func NewSession(cfg Config) *Session {
	normalized := cfg.normalize()
	return &Session{
		Decoder: NewDecoder(normalized),
		Reassembler: NewReassembler(ReassemblyConfig{
			MaxMessageBytes: normalized.MaxReassembledBytes,
			MaxFragments:    normalized.MaxFragments,
		}),
	}
}

// Feed processes one TCP byte chunk. It returns every raw wire frame decoded
// from the chunk and every complete logical message produced by reassembly.
// On a protocol or reassembly error it returns the raw frames decoded before
// the failure together with the error.
func (s *Session) Feed(chunk []byte) (rawFrames []*Frame, messages []*Frame, err error) {
	rawFrames, err = s.Decoder.Feed(chunk)
	if err != nil {
		return rawFrames, nil, err
	}

	for _, raw := range rawFrames {
		message, pushErr := s.Reassembler.Push(raw)
		if pushErr != nil {
			return rawFrames, nil, pushErr
		}
		if message != nil {
			messages = append(messages, message)
		}
	}
	return rawFrames, messages, nil
}

// Finish closes parsing at end of byte stream and checks for truncated or
// unfinished fragments.
func (s *Session) Finish() error {
	if err := s.Decoder.Finish(); err != nil {
		return err
	}
	return s.Reassembler.Finish()
}

// MemoryBytes reports retained decoder and reassembly bytes.
func (s *Session) MemoryBytes() int {
	return s.Decoder.MemoryBytes() + s.Reassembler.MemoryBytes()
}
