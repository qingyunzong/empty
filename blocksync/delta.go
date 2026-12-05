package blocksync

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"hash"
	"io"
)

// Delta stream markers.
const (
	deltaMagic   = uint32(0x44474e42) // "BNGD"
	deltaVersion = uint16(1)

	// OpLiteral introduces a LITERAL run: opcode(1), length(uvarint), bytes.
	OpLiteral byte = 1
	// OpCopy introduces a COPY run: opcode(1), blockIndex(uvarint), count(uvarint).
	OpCopy byte = 2
	// OpEnd terminates the instruction stream and is followed by the 32-byte
	// whole-target SHA-256 trailer.
	OpEnd byte = 3
)

// GenerateDelta scans updated against the receiver's signature and writes the
// delta stream to w. It returns the number of delta bytes written.
//
// The sender builds a hash table bucketed by weak checksum; a strong hash is
// only computed for a window whose weak checksum hits a bucket, so weak
// collisions can never produce a false match. Consecutive matching blocks are
// coalesced into a single COPY instruction and adjacent literal runs are
// coalesced into a single LITERAL instruction.
//
// Working memory is bounded by the longest contiguous run of unmatched bytes
// (up to the whole file when nothing matches); the rolling window itself
// advances in O(1) per input byte.
func GenerateDelta(updated io.Reader, sig *Signature, w io.Writer) (int64, error) {
	if sig == nil {
		return 0, errors.New("blocksync: nil signature")
	}
	if len(sig.BaseHash) != sha256.Size {
		return 0, errors.New("blocksync: invalid baseline hash in signature")
	}

	e := &deltaEncoder{
		w:       w,
		sig:     sig,
		table:   make(map[uint32][]int, len(sig.Blocks)),
		whole:   sha256.New(),
		copyIdx: -1,
	}
	for i, blk := range sig.Blocks {
		e.table[blk.Weak] = append(e.table[blk.Weak], i)
	}
	if len(sig.Blocks) > 0 {
		e.ring = make([]byte, sig.BlockSize)
	}

	if err := e.writeHeader(); err != nil {
		return e.n, err
	}

	// Tee the input so the whole-target hash is computed in the same pass.
	tr := io.TeeReader(updated, e.whole)
	readBuf := make([]byte, 64*1024)

	if len(sig.Blocks) == 0 {
		// Empty baseline: every target byte is necessarily literal.
		if err := e.streamLiterals(tr, readBuf); err != nil {
			return e.n, err
		}
	} else {
		for {
			n, readErr := tr.Read(readBuf)
			if n > 0 {
				e.consume(readBuf[:n])
			}
			if readErr == io.EOF {
				break
			}
			if readErr != nil {
				return e.n, readErr
			}
		}
		// Any bytes that never filled a final full-size window, plus any
		// remaining unmatched prefix, are the trailing literal run.
		if tail := e.tailBytes(); len(e.pending) > 0 || len(tail) > 0 {
			e.literal(append(e.pending, tail...))
		}
	}

	e.flushCopy()
	e.flushLiterals()
	e.write([]byte{OpEnd})
	e.write(e.whole.Sum(nil))
	return e.n, e.err
}

type deltaEncoder struct {
	w   io.Writer
	sig *Signature
	// table buckets block indices by weak checksum.
	table map[uint32][]int
	whole hash.Hash

	// pending holds unmatched bytes preceding the current rolling window.
	// ring is an owned fixed-size ring buffer and head is the index of the
	// oldest window byte, so each slide is an O(1) overwrite with no slice
	// aliasing and no per-byte allocation. The roller describes the weak
	// checksum of the full window once fillLen == BlockSize.
	pending []byte
	ring    []byte
	head    int
	fillLen int
	roller  *Roller

	// Pending merged instruction state.
	copyIdx   int
	copyCount int
	lit       []byte

	n   int64
	err error
}

func (e *deltaEncoder) write(p []byte) error {
	if e.err != nil {
		return e.err
	}
	var n int
	n, e.err = e.w.Write(p)
	e.n += int64(n)
	return e.err
}

func (e *deltaEncoder) writeHeader() error {
	head := make([]byte, 0, 4+2+4+4+sha256.Size)
	tmp4 := make([]byte, 4)
	binary.BigEndian.PutUint32(tmp4, deltaMagic)
	head = append(head, tmp4...)
	binary.BigEndian.PutUint16(tmp4[:2], deltaVersion)
	head = append(head, tmp4[:2]...)
	binary.BigEndian.PutUint32(tmp4, uint32(e.sig.BlockSize))
	head = append(head, tmp4...)
	binary.BigEndian.PutUint32(tmp4, uint32(len(e.sig.Blocks)))
	head = append(head, tmp4...)
	head = append(head, e.sig.BaseHash...)
	return e.write(head)
}

func (e *deltaEncoder) streamLiterals(r io.Reader, readBuf []byte) error {
	for {
		n, err := r.Read(readBuf)
		if n > 0 {
			e.literal(readBuf[:n])
		}
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
	}
}

// consume feeds newly read target bytes into the rolling-window state machine.
func (e *deltaEncoder) consume(chunk []byte) {
	blockSize := e.sig.BlockSize

	for _, by := range chunk {
		if e.fillLen < blockSize {
			// (Re-)fill the ring before any rolling can happen.
			e.ring[e.fillLen] = by
			e.fillLen++
			if e.fillLen == blockSize {
				e.head = 0
				e.roller = NewRoller(append([]byte(nil), e.ring...), blockSize)
				if e.tryMatch() {
					continue
				}
			}
			continue
		}

		// The window is full: slide it one byte in O(1).
		leave := e.ring[e.head]
		e.pending = append(e.pending, leave)
		e.ring[e.head] = by
		e.head = (e.head + 1) % blockSize
		e.roller.Advance(leave, by)
		e.tryMatch()
	}
}

// tryMatch tests the current full window against the baseline table. On a
// match it emits any preceding literal bytes, queues the COPY instruction and
// resets the window for the next fill; it reports whether a match occurred.
func (e *deltaEncoder) tryMatch() bool {
	window := e.windowSnapshot()
	idx, ok := e.find(window, e.roller.Value())
	if !ok {
		return false
	}
	if len(e.pending) > 0 {
		e.literal(e.pending)
		e.pending = e.pending[:0]
	}
	e.queueCopy(idx)
	e.fillLen = 0
	e.head = 0
	e.roller = nil
	return true
}

// windowSnapshot returns the current window bytes in logical (oldest-first)
// order. It allocates only because the strong hash needs a contiguous slice;
// callers already pay for the SHA-256 work on this path.
func (e *deltaEncoder) windowSnapshot() []byte {
	out := make([]byte, e.fillLen)
	for i := range out {
		out[i] = e.ring[(e.head+i)%e.sig.BlockSize]
	}
	return out
}

// tailBytes returns buffered bytes that did not complete a full window after
// the input was fully consumed.
func (e *deltaEncoder) tailBytes() []byte {
	if e.fillLen == 0 {
		return nil
	}
	return e.windowSnapshot()
}

// find returns the block index whose two-level checksum matches window. The
// strong hash is only calculated when the weak checksum has at least one
// candidate, eliminating weak-checksum false positives.
func (e *deltaEncoder) find(window []byte, weak uint32) (int, bool) {
	candidates := e.table[weak]
	if len(candidates) == 0 {
		return 0, false
	}
	strong := StrongHash(e.sig.Salt, window, e.sig.StrongHashLen)
	for _, idx := range candidates {
		if bytes.Equal(strong, e.sig.Blocks[idx].Strong) {
			return idx, true
		}
	}
	return 0, false
}

func (e *deltaEncoder) queueCopy(idx int) {
	if e.copyCount > 0 && idx == e.copyIdx+e.copyCount {
		e.copyCount++
		return
	}
	// A non-adjacent (or first) match: close any pending run first. Any
	// buffered literals have already flushed the previous COPY via literal().
	e.flushCopy()
	e.copyIdx = idx
	e.copyCount = 1
}

func (e *deltaEncoder) flushCopy() {
	if e.copyCount == 0 {
		return
	}
	e.flushLiterals()
	tmp := make([]byte, binary.MaxVarintLen64)
	head := []byte{OpCopy}
	head = appendUvarint(head, uint64(e.copyIdx), tmp)
	head = appendUvarint(head, uint64(e.copyCount), tmp)
	if e.write(head) == nil {
		e.copyIdx = 0
		e.copyCount = 0
	}
}

func (e *deltaEncoder) literal(p []byte) {
	if e.err != nil {
		return
	}
	e.flushCopy()
	e.lit = append(e.lit, p...)
}

func (e *deltaEncoder) flushLiterals() {
	if len(e.lit) == 0 {
		return
	}
	tmp := make([]byte, binary.MaxVarintLen64)
	head := []byte{OpLiteral}
	head = appendUvarint(head, uint64(len(e.lit)), tmp)
	if e.write(head) != nil {
		return
	}
	if e.write(e.lit) == nil {
		e.lit = e.lit[:0]
	}
}

func appendUvarint(dst []byte, v uint64, tmp []byte) []byte {
	n := binary.PutUvarint(tmp, v)
	return append(dst, tmp[:n]...)
}
