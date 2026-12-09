package trackscan

import (
	"encoding/binary"
	"errors"
	"math/rand"
)

// encodeVLQ appends a 1..4 byte big-endian VLQ (MIDI style).
func encodeVLQ(dst []byte, v uint32) []byte {
	var buf [5]byte
	n := 1
	buf[4] = byte(v & 0x7f)
	v >>= 7
	for v != 0 {
		n++
		buf[5-n] = byte(v&0x7f) | 0x80
		v >>= 7
	}
	return append(dst, buf[5-n:]...)
}

// buildTrack renders a small valid-ish track payload with delta times.
func buildTrack(events ...[]byte) []byte {
	var out []byte
	for _, ev := range events {
		out = encodeVLQ(out, 0)
		out = append(out, ev...)
	}
	out = encodeVLQ(out, 0)
	out = append(out, 0xFF, 0x2F, 0x00)
	return out
}

// buildContainer wraps track payloads in DSTS framing.
func buildContainer(tracks map[uint32][]byte, order []uint32) []byte {
	var out []byte
	out = append(out, "DSTS"...)
	out = binary.BigEndian.AppendUint16(out, supportedVer)
	out = binary.BigEndian.AppendUint16(out, uint16(len(order)))
	for _, id := range order {
		payload := tracks[id]
		out = binary.BigEndian.AppendUint32(out, id)
		out = binary.BigEndian.AppendUint32(out, uint32(len(payload)))
		out = append(out, payload...)
	}
	return out
}

// feedFragments feeds data in fixed-size chunks followed by an end flush.
func feedFragments(s *Scanner, data []byte, chunk int) error {
	var err error
	for len(data) > 0 {
		n := chunk
		if n > len(data) {
			n = len(data)
		}
		err = s.Feed(data[:n])
		if err != nil && !errors.Is(err, ErrDone) {
			return err
		}
		data = data[n:]
	}
	flushErr := s.Feed(nil)
	if err == nil {
		err = flushErr
	}
	return err
}

// feedStreamFragments feeds a container in fixed-size chunks.
func feedStreamFragments(s *StreamScanner, data []byte, chunk int) error {
	var err error
	for len(data) > 0 {
		n := chunk
		if n > len(data) {
			n = len(data)
		}
		err = s.Feed(data[:n])
		if err != nil && !errors.Is(err, ErrDone) {
			return err
		}
		data = data[n:]
	}
	flushErr := s.Feed(nil)
	if err == nil {
		err = flushErr
	}
	return err
}

// randomBytes fills b with deterministic pseudo-random bytes.
func randomBytes(rng *rand.Rand, b []byte) {
	for i := range b {
		b[i] = byte(rng.Intn(256))
	}
}
