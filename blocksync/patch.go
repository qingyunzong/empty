package blocksync

import (
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
)

// Integrity and format errors returned during patch application.
var (
	// ErrCorruptDelta is returned when the delta stream is truncated or
	// contains structurally invalid instructions.
	ErrCorruptDelta = errors.New("blocksync: corrupt delta stream")
	// ErrBaselineMismatch is returned when the baseline offered by the
	// receiver does not match the baseline hash recorded in the delta.
	ErrBaselineMismatch = errors.New("blocksync: baseline does not match delta signature")
	// ErrTargetMismatch is returned when the reconstructed file's whole-file
	// hash differs from the target hash recorded in the delta trailer.
	ErrTargetMismatch = errors.New("blocksync: reconstructed target failed integrity check")
)

// Patch reconstructs the updated file into w from baseline (the old file,
// random-access readable) and the delta produced by [GenerateDelta].
//
// The baseline's whole-file SHA-256 is verified against the delta header
// before any instruction is applied, and the reconstructed result is verified
// against the whole-target hash in the delta trailer before success is
// reported, so a mismatched baseline or a tampered/truncated delta can never
// yield a silently wrong file.
func Patch(delta io.Reader, baseline io.ReaderAt, baseSize int64, w io.Writer) error {
	blockSize, blockCount, baseHash, err := readDeltaHeader(delta)
	if err != nil {
		return err
	}

	gotBaseHash, err := hashReaderAt(baseline, baseSize)
	if err != nil {
		return fmt.Errorf("blocksync: hashing baseline: %w", err)
	}
	if !equalBytes(gotBaseHash, baseHash) {
		return ErrBaselineMismatch
	}

	out := sha256.New()
	mw := io.MultiWriter(w, out)
	blockBuf := make([]byte, blockSize)

	for {
		var op [1]byte
		if _, err := io.ReadFull(delta, op[:]); err != nil {
			if errors.Is(err, io.EOF) {
				return fmt.Errorf("%w: missing end marker", ErrCorruptDelta)
			}
			return fmt.Errorf("%w: reading opcode: %v", ErrCorruptDelta, err)
		}

		switch op[0] {
		case OpLiteral:
			length, err := binary.ReadUvarint(byteReaderAt{delta})
			if err != nil {
				return fmt.Errorf("%w: literal length: %v", ErrCorruptDelta, err)
			}
			if length > uint64(baseSize)+(1<<40) {
				return fmt.Errorf("%w: implausible literal length %d", ErrCorruptDelta, length)
			}
			if _, err := io.CopyN(mw, delta, int64(length)); err != nil {
				return fmt.Errorf("%w: literal payload: %v", ErrCorruptDelta, err)
			}

		case OpCopy:
			idx, err := binary.ReadUvarint(byteReaderAt{delta})
			if err != nil {
				return fmt.Errorf("%w: copy index: %v", ErrCorruptDelta, err)
			}
			count, err := binary.ReadUvarint(byteReaderAt{delta})
			if err != nil {
				return fmt.Errorf("%w: copy count: %v", ErrCorruptDelta, err)
			}
			if count == 0 || idx >= uint64(blockCount) ||
				count > uint64(blockCount)-idx {
				return fmt.Errorf("%w: invalid copy range index=%d count=%d blocks=%d",
					ErrCorruptDelta, idx, count, blockCount)
			}
			for j := uint64(0); j < count; j++ {
				blockIdx := idx + j
				offset := int64(blockIdx) * int64(blockSize)
				if offset < 0 || offset >= baseSize {
					return fmt.Errorf("%w: copy offset out of range", ErrCorruptDelta)
				}
				n := int64(blockSize)
				if remain := baseSize - offset; remain < n {
					n = remain
				}
				if _, err := baseline.ReadAt(blockBuf[:n], offset); err != nil {
					return fmt.Errorf("blocksync: reading baseline block %d: %w", blockIdx, err)
				}
				if _, err := mw.Write(blockBuf[:n]); err != nil {
					return fmt.Errorf("blocksync: writing reconstructed block %d: %w", blockIdx, err)
				}
			}

		case OpEnd:
			targetHash := make([]byte, sha256.Size)
			if _, err := io.ReadFull(delta, targetHash); err != nil {
				return fmt.Errorf("%w: target hash: %v", ErrCorruptDelta, err)
			}
			if !equalBytes(out.Sum(nil), targetHash) {
				return ErrTargetMismatch
			}
			// The delta must end exactly after the target hash.
			var extra [1]byte
			if _, err := delta.Read(extra[:]); err != io.EOF {
				if err == nil {
					return fmt.Errorf("%w: trailing bytes after delta", ErrCorruptDelta)
				}
				return fmt.Errorf("%w: %v", ErrCorruptDelta, err)
			}
			return nil

		default:
			return fmt.Errorf("%w: unknown opcode %d", ErrCorruptDelta, op[0])
		}
	}
}

// PatchFile applies delta against baseline and atomically replaces dest with
// the reconstructed file. The new content is written and fsynced to a
// temporary file in dest's directory first, so dest is never left partially
// written: any verification failure removes the temporary file and leaves the
// existing destination untouched.
func PatchFile(delta io.Reader, baseline *os.File, dest string) error {
	st, err := baseline.Stat()
	if err != nil {
		return fmt.Errorf("blocksync: stat baseline: %w", err)
	}
	dir := filepath.Dir(dest)
	tmp, err := os.CreateTemp(dir, ".blocksync-*")
	if err != nil {
		return fmt.Errorf("blocksync: create temp file: %w", err)
	}
	tmpName := tmp.Name()
	cleanup := func() {
		tmp.Close()
		os.Remove(tmpName)
	}

	if err := Patch(delta, baseline, st.Size(), tmp); err != nil {
		cleanup()
		return err
	}
	if err := tmp.Sync(); err != nil {
		cleanup()
		return fmt.Errorf("blocksync: fsync temp file: %w", err)
	}
	if err := tmp.Close(); err != nil {
		os.Remove(tmpName)
		return fmt.Errorf("blocksync: close temp file: %w", err)
	}
	if err := os.Rename(tmpName, dest); err != nil {
		os.Remove(tmpName)
		return fmt.Errorf("blocksync: atomic rename: %w", err)
	}
	return nil
}

func readDeltaHeader(delta io.Reader) (blockSize, blockCount int, baseHash []byte, err error) {
	head := make([]byte, 4+2+4+4+sha256.Size)
	if _, err = io.ReadFull(delta, head); err != nil {
		return 0, 0, nil, fmt.Errorf("%w: header: %v", ErrCorruptDelta, err)
	}
	pos := 0
	if binary.BigEndian.Uint32(head[pos:]) != deltaMagic {
		return 0, 0, nil, fmt.Errorf("%w: bad magic", ErrCorruptDelta)
	}
	pos += 4
	if binary.BigEndian.Uint16(head[pos:]) != deltaVersion {
		return 0, 0, nil, fmt.Errorf("%w: unsupported version", ErrCorruptDelta)
	}
	pos += 2
	blockSize = int(binary.BigEndian.Uint32(head[pos:]))
	pos += 4
	if blockSize <= 0 {
		return 0, 0, nil, fmt.Errorf("%w: invalid block size", ErrCorruptDelta)
	}
	blockCount = int(binary.BigEndian.Uint32(head[pos:]))
	pos += 4
	if blockCount < 0 {
		return 0, 0, nil, fmt.Errorf("%w: invalid block count", ErrCorruptDelta)
	}
	baseHash = append([]byte(nil), head[pos:pos+sha256.Size]...)
	return blockSize, blockCount, baseHash, nil
}

func hashReaderAt(r io.ReaderAt, size int64) ([]byte, error) {
	h := sha256.New()
	buf := make([]byte, 64*1024)
	var offset int64
	for offset < size {
		n := int64(len(buf))
		if size-offset < n {
			n = size - offset
		}
		if _, err := r.ReadAt(buf[:n], offset); err != nil {
			return nil, err
		}
		h.Write(buf[:n])
		offset += n
	}
	return h.Sum(nil), nil
}

func equalBytes(a, b []byte) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

// byteReaderAt adapts an io.Reader to io.ByteReader for binary.ReadUvarint.
type byteReaderAt struct{ r io.Reader }

func (b byteReaderAt) ReadByte() (byte, error) {
	var buf [1]byte
	_, err := io.ReadFull(b.r, buf[:])
	return buf[0], err
}
