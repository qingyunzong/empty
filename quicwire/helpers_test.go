package quicwire

import "io"

// slowReader yields at most step bytes per Read, simulating a fragmented
// network stream.
type slowReader struct {
	data []byte
	pos  int
	step int
}

func (s *slowReader) Read(p []byte) (int, error) {
	if s.pos >= len(s.data) {
		return 0, io.EOF
	}
	n := s.step
	if n > len(p) {
		n = len(p)
	}
	if n > len(s.data)-s.pos {
		n = len(s.data) - s.pos
	}
	copy(p, s.data[s.pos:s.pos+n])
	s.pos += n
	return n, nil
}

// errReader always fails, used to ensure reader errors propagate cleanly.
type errReader struct{ err error }

func (e errReader) Read(p []byte) (int, error) { return 0, e.err }
