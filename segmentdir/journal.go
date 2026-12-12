package segmentdir

import (
	"encoding/binary"
	"io"
	"os"
	"path/filepath"
	"sync"
)

const (
	manifestName  = "manifest.dat"
	manifestTmp   = "manifest.tmp"
	manifestMagic = "SEGDIR\x01"
)

const (
	recRegister   = 1
	recCommit     = 2
	recCheckpoint = 3
)

// journal is the append-only, checksummed manifest. All methods are safe for
// concurrent use; writes are serialized by mu.
type journal struct {
	root string
	mu   sync.Mutex
	f    *os.File
	off  int64
}

func openJournal(dir string) (*journal, error) {
	path := filepath.Join(dir, manifestName)
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, err
	}
	st, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, err
	}
	j := &journal{root: dir, f: f, off: st.Size()}
	if st.Size() == 0 {
		if _, err := f.WriteString(manifestMagic); err != nil {
			f.Close()
			return nil, err
		}
		j.off = int64(len(manifestMagic))
	}
	return j, nil
}

// append writes one framed record. The write happens in a single syscall so a
// crash can only leave the whole frame or nothing of it; a partial frame is
// detected and discarded on replay.
func (j *journal) append(encode func() []byte, sync bool) error {
	payload := encode()
	buf := buildFrame(nil, payload)

	j.mu.Lock()
	defer j.mu.Unlock()
	// Seek to the end explicitly: Checkpoint may have replaced the file while
	// an older descriptor retained a stale offset.
	if _, err := j.f.Seek(0, io.SeekEnd); err != nil {
		return err
	}
	if _, err := j.f.Write(buf); err != nil {
		return err
	}
	pos, err := j.f.Seek(0, io.SeekCurrent)
	if err != nil {
		return err
	}
	j.off = pos
	if sync {
		return j.f.Sync()
	}
	return nil
}

func (j *journal) sync() error {
	j.mu.Lock()
	defer j.mu.Unlock()
	return j.f.Sync()
}

func (j *journal) close() error {
	j.mu.Lock()
	defer j.mu.Unlock()
	return j.f.Close()
}

// frameReader streams frames with exact byte-position tracking, which lets
// replay truncate a torn tail at the right offset without buffering ambiguity.
type frameReader struct {
	f   *os.File
	pos int64
}

func (r *frameReader) readByte() (byte, error) {
	var b [1]byte
	_, err := io.ReadFull(r.f, b[:])
	if err != nil {
		return 0, err
	}
	r.pos++
	return b[0], nil
}

func (r *frameReader) readUvarint() (uint64, error) {
	var x uint64
	var s uint
	for i := 0; i < binary.MaxVarintLen64; i++ {
		b, err := r.readByte()
		if err != nil {
			return 0, classify(err)
		}
		if b < 0x80 {
			if i == binary.MaxVarintLen64-1 && b > 1 {
				return 0, errCorruptJournal
			}
			return x | uint64(b)<<s, nil
		}
		x |= uint64(b&0x7f) << s
		s += 7
	}
	// More than MaxVarintLen64 continuation bytes at a frame boundary means
	// real corruption rather than a torn tail.
	return 0, errCorruptJournal
}

func (r *frameReader) readBytes() ([]byte, error) {
	n, err := r.readUvarint()
	if err != nil {
		return nil, err
	}
	buf := make([]byte, n)
	if n > 0 {
		if _, err := io.ReadFull(r.f, buf); err != nil {
			return nil, err
		}
		r.pos += int64(n)
	}
	return buf, nil
}

// errCorruptJournal marks an irrecoverably malformed frame (as opposed to a
// clean EOF or a short torn tail).
var errCorruptJournal = journalError("corrupt journal frame")

type journalError string

func (e journalError) Error() string { return string(e) }

// replayResult carries the state reconstructed from the durable journal.
type replayResult struct {
	registered map[uint64]Segment
	active     []uint64 // ordered by MinKey
	nextID     uint64
	gen        uint64
	goodOffset int64 // end of the last fully intact frame
	hadTorn    bool
}
