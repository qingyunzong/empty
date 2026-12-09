package segmentpool

import (
	"bytes"
	"os"
	"path/filepath"
	"sort"
)

// Recovery operation labels reported in RecoveryReport.Actions.
const (
	RecoveryRemovedBlank    = "removed_blank"
	RecoveryRemovedStranded = "removed_stranded_spare"
	RecoveryRemovedWarming  = "removed_warming"
	RecoveryRemovedStale    = "removed_stale_spare"
	RecoveryPromotedSpare   = "promoted_spare"
	RecoveryRenumberedSpare = "renumbered_spare"
	RecoveryQuarantined     = "quarantined"
	RecoveryTruncatedTail   = "truncated_invalid_tail"
	RecoveryAdoptedSegment  = "adopted_segment"
	RecoveryWarning         = "warning"
)

// RecoveryAction describes one non-fatal decision made while opening a pool.
type RecoveryAction struct {
	Op     string `json:"op"`
	Path   string `json:"path,omitempty"`
	Seq    uint64 `json:"seq,omitempty"`
	Detail string `json:"detail,omitempty"`
}

// RecoveryReport is a snapshot of startup recovery work.
type RecoveryReport struct {
	Actions []RecoveryAction `json:"actions,omitempty"`

	SegmentCount int    `json:"segment_count"`
	MaxSeq       uint64 `json:"max_seq"`

	BlankRemoved          int `json:"blank_removed"`
	StrandedSparesRemoved int `json:"stranded_spares_removed"`
	WarmingRemoved        int `json:"warming_removed"`
	StaleSparesRemoved    int `json:"stale_spares_removed"`
	SparesPromoted        int `json:"spares_promoted"`
	SparesRenumbered      int `json:"spares_renumbered"`
	Quarantined           int `json:"quarantined"`
	TruncatedTails        int `json:"truncated_tails"`

	// MissingSegments lists a bounded sample of gaps between the lowest and
	// highest accepted sequence number. Gaps are reported but never fatal.
	MissingSegments []uint64 `json:"missing_segments,omitempty"`
}

// Empty reports whether recovery performed no work and found no gaps.
func (r RecoveryReport) Empty() bool {
	return len(r.Actions) == 0 && len(r.MissingSegments) == 0
}

func (r *RecoveryReport) add(op, path string, seq uint64, detail string) {
	r.Actions = append(r.Actions, RecoveryAction{Op: op, Path: path, Seq: seq, Detail: detail})
	switch op {
	case RecoveryRemovedBlank:
		r.BlankRemoved++
	case RecoveryRemovedStranded:
		r.StrandedSparesRemoved++
	case RecoveryRemovedWarming:
		r.WarmingRemoved++
	case RecoveryRemovedStale:
		r.StaleSparesRemoved++
	case RecoveryPromotedSpare:
		r.SparesPromoted++
	case RecoveryRenumberedSpare:
		r.SparesRenumbered++
	case RecoveryQuarantined:
		r.Quarantined++
	case RecoveryTruncatedTail:
		r.TruncatedTails++
	}
}

func (r RecoveryReport) clone() RecoveryReport {
	out := r
	out.Actions = append([]RecoveryAction(nil), r.Actions...)
	out.MissingSegments = append([]uint64(nil), r.MissingSegments...)
	return out
}

type fileClass uint8

const (
	fileValid fileClass = iota
	fileBlank
	fileStandby
	fileTorn
	fileShort
	fileForeign
)

type fileInspection struct {
	class     fileClass
	header    segmentHeader
	dataEnd   int64
	records   uint64
	size      int64
	truncated bool
}

// inspectFile classifies one candidate file. repairTail truncates an invalid
// record tail back to the last valid record boundary. Only valid active
// headers are ever considered as segments.
func inspectFile(path string, repairTail bool) (fileInspection, error) {
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return fileInspection{}, err
	}
	defer f.Close()

	info, err := f.Stat()
	if err != nil {
		return fileInspection{}, err
	}
	size := info.Size()
	ins := fileInspection{size: size, dataEnd: HeaderSize}

	h, prefix, headerErr := readHeaderAt(f, size)
	if size == 0 {
		ins.class = fileBlank
		return ins, nil
	}
	if headerErr != nil {
		if headerLooksBlank(prefix) {
			ins.class = fileBlank
			return ins, nil
		}
		if int64(len(prefix)) < HeaderSize {
			ins.class = fileShort
			return ins, nil
		}
		switch {
		case bytes.Equal(prefix[0:8], magicStandby[:]):
			ins.class = fileStandby
		default:
			ins.class = fileForeign
		}
		return ins, nil
	}
	if h.Kind == headerKindStandby {
		ins.class = fileStandby
		ins.header = h
		return ins, nil
	}
	if h.Kind != headerKindActive || h.Seq == 0 {
		ins.class = fileTorn
		return ins, nil
	}

	ins.class = fileValid
	ins.header = h
	end, count, badTail, scanErr := scanRecords(f, HeaderSize, size)
	if scanErr != nil {
		return ins, scanErr
	}
	ins.dataEnd = end
	ins.records = count
	if badTail {
		ins.truncated = true
		if repairTail && end >= HeaderSize && end < size {
			if err := f.Truncate(end); err != nil {
				return ins, err
			}
		}
	}
	return ins, nil
}

type readyCandidate struct {
	path    string
	nonce   string
	header  segmentHeader
	dataEnd int64
	records uint64
	size    int64
}

func (c readyCandidate) seq() uint64 { return c.header.Seq }

type recoveryState struct {
	metas       []*segmentMeta
	ready       []readyCandidate
	maxSeq      uint64
	nextPrepare uint64
	report      RecoveryReport
}

func recoverRoot(root string, cfg Config) (recoveryState, error) {
	var st recoveryState
	segDir := filepath.Join(root, "segments")
	poolDir := filepath.Join(root, ".pool")

	metas, maxSeq, report, err := recoverSegments(root, segDir, cfg)
	if err != nil {
		return st, err
	}
	st.metas = metas
	st.maxSeq = maxSeq
	st.report = report

	existing := make(map[uint64]bool, len(st.metas))
	for _, m := range st.metas {
		existing[m.Seq] = true
	}
	ready, nextPrepare, promoted, err := recoverPool(root, poolDir, st.maxSeq, existing, &st.report)
	if err != nil {
		return st, err
	}
	if len(promoted) > 0 {
		st.metas = append(st.metas, promoted...)
		sort.Slice(st.metas, func(i, j int) bool { return st.metas[i].Seq < st.metas[j].Seq })
		st.maxSeq = st.metas[len(st.metas)-1].Seq
		st.report.MissingSegments = findGaps(st.metas)
	}
	st.ready = ready
	st.nextPrepare = nextPrepare
	st.report.SegmentCount = len(st.metas)
	st.report.MaxSeq = st.maxSeq
	return st, nil
}

func recoverSegments(root, segDir string, cfg Config) ([]*segmentMeta, uint64, RecoveryReport, error) {
	var report RecoveryReport
	entries, err := os.ReadDir(segDir)
	if err != nil {
		return nil, 0, report, err
	}

	bySeq := make(map[uint64]*segmentMeta)
	for _, entry := range entries {
		if entry.IsDir() {
			continue
		}
		path := filepath.Join(segDir, entry.Name())
		statedSeq, ok := parseSegmentFileName(entry.Name())
		if !ok {
			// Not part of this package's segment namespace.
			continue
		}
		ins, err := inspectFile(path, true)
		if err != nil {
			report.add(RecoveryWarning, path, statedSeq, "cannot inspect: "+err.Error())
			continue
		}
		switch ins.class {
		case fileBlank:
			if rmErr := os.Remove(path); rmErr != nil {
				report.add(RecoveryWarning, path, statedSeq, "cannot remove blank file: "+rmErr.Error())
			} else {
				report.add(RecoveryRemovedBlank, path, statedSeq, "zero-filled or unheadered segment")
			}
		case fileStandby:
			if rmErr := os.Remove(path); rmErr != nil {
				report.add(RecoveryWarning, path, statedSeq, "cannot remove stranded spare: "+rmErr.Error())
			} else {
				report.add(RecoveryRemovedStranded, path, statedSeq, "pool header found in segment namespace")
			}
		case fileShort, fileTorn, fileForeign:
			if qPath, qErr := moveToQuarantine(root, path); qErr != nil {
				report.add(RecoveryWarning, path, statedSeq, "cannot quarantine invalid segment: "+qErr.Error())
			} else {
				report.add(RecoveryQuarantined, qPath, statedSeq, "segment header is incomplete or invalid")
			}
		case fileValid:
			h := ins.header
			if ins.truncated {
				report.add(RecoveryTruncatedTail, path, h.Seq, "removed bytes after last valid record")
			}

			canonical := segmentFileName(h.Seq)
			canonicalPath := filepath.Join(segDir, canonical)
			if entry.Name() != canonical {
				if _, statErr := os.Stat(canonicalPath); statErr == nil {
					if qPath, qErr := moveToQuarantine(root, path); qErr == nil {
						report.add(RecoveryQuarantined, qPath, h.Seq, "duplicate sequence in non-canonical file")
					}
					continue
				}
				if renErr := os.Rename(path, canonicalPath); renErr != nil {
					report.add(RecoveryWarning, path, h.Seq, "cannot adopt header sequence: "+renErr.Error())
					continue
				}
				report.add(RecoveryAdoptedSegment, canonicalPath, h.Seq, "renamed to header sequence")
				path = canonicalPath
			}

			meta := &segmentMeta{Seq: h.Seq, Path: path, End: ins.dataEnd, Records: ins.records}
			if existing, dup := bySeq[h.Seq]; dup {
				if existing.End >= meta.End {
					if qPath, qErr := moveToQuarantine(root, meta.Path); qErr == nil {
						report.add(RecoveryQuarantined, qPath, h.Seq, "duplicate segment kept the longer copy")
					}
					continue
				}
				if qPath, qErr := moveToQuarantine(root, existing.Path); qErr == nil {
					report.add(RecoveryQuarantined, qPath, existing.Seq, "duplicate segment kept the longer copy")
				}
			}
			bySeq[h.Seq] = meta
		}
	}

	metas := make([]*segmentMeta, 0, len(bySeq))
	for _, m := range bySeq {
		metas = append(metas, m)
	}
	sort.Slice(metas, func(i, j int) bool { return metas[i].Seq < metas[j].Seq })
	if len(metas) > 0 {
		report.MaxSeq = metas[len(metas)-1].Seq
		report.MissingSegments = findGaps(metas)
	}
	report.SegmentCount = len(metas)
	return metas, report.MaxSeq, report, nil
}

func findGaps(metas []*segmentMeta) []uint64 {
	if len(metas) < 2 {
		return nil
	}
	const keep = 64
	var gaps []uint64
	for i := 1; i < len(metas); i++ {
		prev, cur := metas[i-1].Seq, metas[i].Seq
		if cur <= prev+1 {
			continue
		}
		for missing := prev + 1; missing < cur && len(gaps) < keep; missing++ {
			gaps = append(gaps, missing)
		}
	}
	return gaps
}

func recoverPool(root, poolDir string, maxSeq uint64, existing map[uint64]bool, report *RecoveryReport) ([]readyCandidate, uint64, []*segmentMeta, error) {
	entries, err := os.ReadDir(poolDir)
	if err != nil {
		return nil, 0, nil, err
	}
	var candidates []readyCandidate
	var promoted []*segmentMeta

	for _, entry := range entries {
		if entry.IsDir() {
			continue
		}
		name := entry.Name()
		seq, nonce, state, ok := parsePoolFileName(name)
		if !ok {
			continue
		}
		path := filepath.Join(poolDir, name)
		switch state {
		case StateWarming:
			// A warming file is never eligible. It may be a partially
			// allocated file or a fully stamped file that crashed before its
			// state-tag rename; both are safe to discard.
			if rmErr := os.Remove(path); rmErr != nil {
				report.add(RecoveryWarning, path, seq, "cannot remove warming spare: "+rmErr.Error())
			} else {
				report.add(RecoveryRemovedWarming, path, seq, "unpublished warming spare")
			}
		case StateReady:
			ins, insErr := inspectFile(path, true)
			if insErr != nil {
				report.add(RecoveryWarning, path, seq, "cannot inspect spare: "+insErr.Error())
				continue
			}
			switch ins.class {
			case fileBlank:
				if rmErr := os.Remove(path); rmErr != nil {
					report.add(RecoveryWarning, path, seq, "cannot remove blank spare: "+rmErr.Error())
				} else {
					report.add(RecoveryRemovedBlank, path, seq, "blank ready spare")
				}
			case fileStandby:
				if rmErr := os.Remove(path); rmErr != nil {
					report.add(RecoveryWarning, path, seq, "cannot remove standby spare: "+rmErr.Error())
				} else {
					report.add(RecoveryRemovedStranded, path, seq, "standby header in ready namespace")
				}
			case fileShort, fileTorn, fileForeign:
				if qPath, qErr := moveToQuarantine(root, path); qErr != nil {
					report.add(RecoveryWarning, path, seq, "cannot quarantine invalid spare: "+qErr.Error())
				} else {
					report.add(RecoveryQuarantined, qPath, seq, "ready spare has no valid epoch header")
				}
			case fileValid:
				h := ins.header
				if h.Seq == 0 {
					if rmErr := os.Remove(path); rmErr != nil {
						report.add(RecoveryWarning, path, seq, "cannot remove zero-sequence spare: "+rmErr.Error())
					}
					continue
				}
				if ins.truncated {
					report.add(RecoveryTruncatedTail, path, h.Seq, "ready spare had an invalid record tail")
				}
				if h.Seq <= maxSeq {
					if ins.dataEnd > HeaderSize && !existing[h.Seq] {
						// A record-bearing spare in a sequence hole can only be
						// an interrupted rollover whose rename was overtaken by
						// a later durable directory entry. Publish it to fill
						// the gap rather than silently discarding its records.
						dst := filepath.Join(root, "segments", segmentFileName(h.Seq))
						if _, statErr := os.Stat(dst); os.IsNotExist(statErr) {
							if renErr := os.Rename(path, dst); renErr == nil {
								bestEffortSyncDir(filepath.Dir(dst))
								report.add(RecoveryPromotedSpare, dst, h.Seq, "filled a segment sequence gap")
								promoted = append(promoted, &segmentMeta{
									Seq: h.Seq, Path: dst, End: ins.dataEnd, Records: ins.records,
								})
								existing[h.Seq] = true
								continue
							}
						}
					}
					if ins.dataEnd > HeaderSize {
						if qPath, qErr := moveToQuarantine(root, path); qErr == nil {
							report.add(RecoveryQuarantined, qPath, h.Seq, "record-bearing spare duplicates a published segment")
						}
						continue
					}
					if rmErr := os.Remove(path); rmErr != nil {
						report.add(RecoveryWarning, path, seq, "cannot remove stale spare: "+rmErr.Error())
					} else {
						report.add(RecoveryRemovedStale, path, h.Seq, "sequence already published")
					}
					continue
				}
				candidates = append(candidates, readyCandidate{
					path: path, nonce: nonce, header: h,
					dataEnd: ins.dataEnd, records: ins.records, size: ins.size,
				})
			}
		}
	}

	// A ready file that contains records and is exactly the next sequence was
	// a rollover whose rename did not survive. Publishing it recovers the
	// already-written records instead of discarding them.
	for {
		didPromote := false
		sortCandidates(candidates)
		for i, c := range candidates {
			if c.seq() != maxSeq+1 || c.dataEnd <= HeaderSize {
				continue
			}
			dst := filepath.Join(root, "segments", segmentFileName(c.seq()))
			if _, statErr := os.Stat(dst); statErr == nil {
				break
			}
			if renErr := os.Rename(c.path, dst); renErr != nil {
				report.add(RecoveryWarning, c.path, c.seq(), "cannot promote interrupted rollover: "+renErr.Error())
				break
			}
			bestEffortSyncDir(filepath.Dir(dst))
			report.add(RecoveryPromotedSpare, dst, c.seq(), "recovered records written before a lost rename")
			maxSeq = c.seq()
			promoted = append(promoted, &segmentMeta{
				Seq: c.seq(), Path: dst, End: c.dataEnd, Records: c.records,
			})
			candidates = append(candidates[:i], candidates[i+1:]...)
			didPromote = true
			break
		}
		if !didPromote {
			break
		}
	}

	// Normalize remaining empty spares into a contiguous sequence range
	// starting at maxSeq+1. Renumbering a prepared but unused file is cheap
	// and avoids a permanent hole if a warmer preparation failed.
	sortCandidates(candidates)
	expected := maxSeq + 1
	kept := make([]readyCandidate, 0, len(candidates))
	for _, c := range candidates {
		if c.seq() < expected {
			if rmErr := os.Remove(c.path); rmErr == nil {
				report.add(RecoveryRemovedStale, c.path, c.seq(), "duplicate or stale pool sequence")
			}
			continue
		}
		if c.dataEnd > HeaderSize {
			if qPath, qErr := moveToQuarantine(root, c.path); qErr == nil {
				report.add(RecoveryQuarantined, qPath, c.seq(), "record-bearing spare is not the next segment")
			}
			continue
		}
		if c.seq() > expected {
			newPath, rnErr := renumberReadyFile(root, c.path, c.nonce, expected)
			if rnErr != nil {
				if qPath, qErr := moveToQuarantine(root, c.path); qErr == nil {
					report.add(RecoveryQuarantined, qPath, c.seq(), "cannot renumber spare: "+rnErr.Error())
				}
				continue
			}
			report.add(RecoveryRenumberedSpare, newPath, expected, "closed sequence gap")
			c.path = newPath
			c.header.Seq = expected
		} else {
			// Normalize a filename whose embedded sequence disagrees with its
			// header so the state tag and epoch remain consistent.
			want := poolFileName(expected, c.nonce, StateReady)
			if filepath.Base(c.path) != want {
				if _, statErr := os.Stat(filepath.Join(poolDir, want)); statErr == nil {
					if qPath, qErr := moveToQuarantine(root, c.path); qErr == nil {
						report.add(RecoveryQuarantined, qPath, expected, "duplicate ready sequence")
					}
					continue
				}
				newPath := filepath.Join(poolDir, want)
				if renErr := os.Rename(c.path, newPath); renErr != nil {
					report.add(RecoveryWarning, c.path, expected, "cannot normalize spare name: "+renErr.Error())
					continue
				}
				c.path = newPath
			}
		}
		kept = append(kept, c)
		expected++
	}

	report.MaxSeq = maxSeq
	return kept, expected, promoted, nil
}

func sortCandidates(c []readyCandidate) {
	sort.Slice(c, func(i, j int) bool { return c[i].seq() < c[j].seq() })
}

func renumberReadyFile(root, path, nonce string, seq uint64) (string, error) {
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return "", err
	}
	h := newHeader(seq, randomUint64(), headerKindActive)
	block := encodeHeader(h)
	if _, err := f.WriteAt(block, 0); err != nil {
		_ = f.Close()
		return "", err
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		return "", err
	}
	if err := f.Close(); err != nil {
		return "", err
	}
	poolDir := filepath.Join(root, ".pool")
	dst := filepath.Join(poolDir, poolFileName(seq, nonce, StateReady))
	if err := os.Rename(path, dst); err != nil {
		return "", err
	}
	bestEffortSyncDir(poolDir)
	return dst, nil
}
