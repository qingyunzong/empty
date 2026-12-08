package doublebuf

import (
	"strconv"
	"strings"
)

// recover replays every intact frame from segment files first, then the
// forced-shutdown pending journal. Frames within a file are ordered; a torn
// final frame is discarded after its intact prefix. Replayed records are
// de-duplicated by LSN so replaying a spill after a partially completed
// flush cannot resurrect stale versions.
func (s *Store) recover() (uint64, uint64, error) {
	var maxLSN uint64
	var maxSeq uint64

	segNames, err := s.fs.List(join(s.dir, segmentsDir))
	if err != nil {
		return 0, 0, err
	}
	seqs := make([]uint64, 0, len(segNames))
	for _, name := range segNames {
		seq, ok := parseSegmentName(name)
		if !ok {
			continue
		}
		seqs = append(seqs, seq)
		if seq > maxSeq {
			maxSeq = seq
		}
	}

	for _, seq := range seqs {
		data, err := s.fs.ReadAll(s.segmentPath(seq))
		if err != nil {
			return 0, 0, err
		}
		frames, _, err := scanFrames(data)
		if err != nil && len(frames) == 0 && len(data) > 0 {
			// A wholly unreadable segment is a real corruption signal; a
			// torn tail with intact prefix is handled by replay.
			return 0, 0, err
		}
		for _, f := range frames {
			lsn := s.applyFrame(f)
			if lsn > maxLSN {
				maxLSN = lsn
			}
		}
	}

	pendingPath := join(s.dir, pendingDir, pendingFile)
	if data, err := s.fs.ReadAll(pendingPath); err == nil && len(data) > 0 {
		frames, _, _ := scanFrames(data)
		for _, f := range frames {
			lsn := s.applyFrame(f)
			if lsn > maxLSN {
				maxLSN = lsn
			}
		}
		// The journal has been consumed. Remove it so a later crash cannot
		// replay frames that are already present in the segments.
		if err := s.fs.Remove(pendingPath); err != nil {
			return 0, 0, err
		}
	}

	return maxLSN, maxSeq, nil
}

// applyFrame indexes every record in the frame unless a newer version of the
// key is already known. It returns the highest LSN seen in the frame.
func (s *Store) applyFrame(f parsedFrame) uint64 {
	var high uint64
	for _, r := range f.recs {
		if r.LSN > high {
			high = r.LSN
		}
		s.indexMu.Lock()
		cur, ok := s.index[r.Key]
		if !ok || r.LSN > cur.lsn {
			s.index[r.Key] = recordEntry{lsn: r.LSN, val: append([]byte(nil), r.Val...)}
		}
		s.indexMu.Unlock()
		s.replayed.Add(1)
	}
	return high
}

func parseSegmentName(name string) (uint64, bool) {
	if !strings.HasPrefix(name, "wal-") {
		return 0, false
	}
	seq, err := strconv.ParseUint(strings.TrimPrefix(name, "wal-"), 10, 64)
	if err != nil {
		return 0, false
	}
	return seq, true
}
