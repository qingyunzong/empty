package segmentdir

import (
	"bytes"
	"errors"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sort"
)

// replay reconstructs directory state from the durable manifest.
//
// The manifest is read frame by frame. A clean EOF ends replay; a short read
// (torn tail from a kill mid-write) or a checksum mismatch ends replay at the
// last intact frame and flags the tail for truncation. Only a structurally
// invalid frame at a frame boundary is a hard error.
func replay(j *journal) (replayResult, error) {
	res := replayResult{
		registered: make(map[uint64]Segment),
		goodOffset: int64(len(manifestMagic)),
	}
	path := filepath.Join(j.root, manifestName)
	f, err := os.Open(path)
	if err != nil {
		return res, err
	}
	defer f.Close()

	magic := make([]byte, len(manifestMagic))
	if _, err := io.ReadFull(f, magic); err != nil {
		return res, errCorruptJournal
	}
	if string(magic) != manifestMagic {
		return res, errCorruptJournal
	}
	r := &frameReader{f: f, pos: res.goodOffset}

	active := make(map[uint64]Segment)
	var nextID uint64 = 1
	var gen uint64

	for {
		frameStart := r.pos
		payload, err := readFrame(r)
		if err == io.EOF {
			break
		}
		if errors.Is(err, errTornTail) {
			res.hadTorn = true
			break
		}
		if err != nil {
			return res, err
		}
		rec, err := decodeRecord(payload)
		if err != nil {
			// Checksum already verified, so malformed content means real
			// corruption rather than a torn write.
			return res, err
		}
		switch rec.typ {
		case recRegister:
			s := rec.segment
			res.registered[s.ID] = s
			active[s.ID] = s
			if s.ID >= nextID {
				nextID = s.ID + 1
			}
		case recCommit:
			for _, s := range rec.added {
				res.registered[s.ID] = s
				active[s.ID] = s
				if s.ID >= nextID {
					nextID = s.ID + 1
				}
			}
			for _, id := range rec.removed {
				delete(active, id)
			}
		case recCheckpoint:
			active = make(map[uint64]Segment, len(rec.active))
			for _, s := range rec.active {
				active[s.ID] = s
				res.registered[s.ID] = s
				if s.ID >= nextID {
					nextID = s.ID + 1
				}
			}
		}
		gen = rec.gen
		res.goodOffset = frameStart + int64(frameLen(payload))
	}

	ids := make([]uint64, 0, len(active))
	for id := range active {
		ids = append(ids, id)
	}
	sort.Slice(ids, func(i, k int) bool {
		return bytes.Compare(active[ids[i]].MinKey, active[ids[k]].MinKey) < 0
	})
	res.active = ids
	res.nextID = nextID
	res.gen = gen
	return res, nil
}

var errTornTail = journalError("torn journal tail")

// readFrame reads one length/crc/payload frame. A short read at any point is
// reported as errTornTail because frames are written atomically.
func readFrame(r *frameReader) ([]byte, error) {
	length, err := r.readUvarint()
	if err == io.EOF {
		return nil, io.EOF
	}
	if err != nil {
		return nil, classify(err)
	}
	wantCRC, err := r.readUvarint()
	if err != nil {
		return nil, classify(err)
	}
	payload := make([]byte, length)
	if length > 0 {
		if _, err := io.ReadFull(r.f, payload); err != nil {
			return nil, errTornTail
		}
		r.pos += int64(length)
	}
	if uint64(crc32.ChecksumIEEE(payload)) != wantCRC {
		return nil, errTornTail
	}
	return payload, nil
}

func classify(err error) error {
	if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
		return errTornTail
	}
	return err
}

func frameLen(payload []byte) int {
	return uvarLen(uint64(len(payload))) +
		uvarLen(uint64(crc32.ChecksumIEEE(payload))) + len(payload)
}

func uvarLen(v uint64) int {
	n := 1
	for v >= 0x80 {
		v >>= 7
		n++
	}
	return n
}
