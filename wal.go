package taskstate

import (
	"encoding/binary"
	"hash/crc32"
	"io"
)

const (
	walHeaderSize    = 16
	recordHeaderSize = 24
	// replayMaxRecordBytes is independent of the configurable write limit so
	// opening a WAL with a smaller Options value cannot discard older records.
	replayMaxRecordBytes = 1 << 30

	recordCreate   byte = 1
	recordClaim    byte = 2
	recordRenew    byte = 3
	recordComplete byte = 4
	recordFail     byte = 5
	recordRelease  byte = 6
	recordCancel   byte = 7
)

var (
	walMagic    = [8]byte{'T', 'A', 'S', 'K', 'W', 'A', 'L', '1'}
	recordMagic = [4]byte{'P', 'T', 'S', '1'}
	castagnoli  = crc32.MakeTable(crc32.Castagnoli)
)

type walBatch struct {
	buf  []byte
	done chan struct{}
	err  error
}

func newBatch() *walBatch {
	return &walBatch{done: make(chan struct{})}
}

func appendString(dst []byte, s string) []byte {
	dst = binary.AppendUvarint(dst, uint64(len(s)))
	return append(dst, s...)
}

func appendBytes(dst []byte, p []byte) []byte {
	dst = binary.AppendUvarint(dst, uint64(len(p)))
	return append(dst, p...)
}

func readUvarint(src []byte, off *int) (uint64, bool) {
	if *off >= len(src) {
		return 0, false
	}
	v, n := binary.Uvarint(src[*off:])
	if n <= 0 {
		return 0, false
	}
	*off += n
	return v, true
}

func readVarint(src []byte, off *int) (int64, bool) {
	if *off >= len(src) {
		return 0, false
	}
	v, n := binary.Varint(src[*off:])
	if n <= 0 {
		return 0, false
	}
	*off += n
	return v, true
}

func readBytes(src []byte, off *int) ([]byte, bool) {
	n, ok := readUvarint(src, off)
	if !ok || n > uint64(len(src)-*off) {
		return nil, false
	}
	end := *off + int(n)
	p := append([]byte(nil), src[*off:end]...)
	*off = end
	return p, true
}

func readString(src []byte, off *int) (string, bool) {
	n, ok := readUvarint(src, off)
	if !ok || n > uint64(len(src)-*off) {
		return "", false
	}
	end := *off + int(n)
	s := string(src[*off:end])
	*off = end
	return s, true
}

// beginRecordLocked reserves a record in the current batch. The caller must
// call finishRecordLocked before unlocking the store.
func (s *Store) beginRecordLocked(typ byte) (*walBatch, int, int, error) {
	if s.seq == ^uint64(0) {
		return nil, 0, 0, ErrSequenceOverflow
	}
	if s.cur == nil {
		s.cur = newBatch()
	}
	if len(s.cur.buf) >= s.opts.MaxBatchBytes && len(s.cur.buf) != 0 {
		s.sealLocked()
		s.cur = newBatch()
	}

	b := s.cur
	start := len(b.buf)
	s.seq++

	var hdr [recordHeaderSize]byte
	copy(hdr[0:4], recordMagic[:])
	hdr[4] = typ
	binary.LittleEndian.PutUint64(hdr[8:16], s.seq)
	b.buf = append(b.buf, hdr[:]...)
	return b, start, start + recordHeaderSize, nil
}

func (s *Store) finishRecordLocked(b *walBatch, start, payloadStart int) error {
	payloadLen := len(b.buf) - payloadStart
	if payloadLen > s.opts.MaxRecordBytes-recordHeaderSize {
		b.buf = b.buf[:start]
		s.seq--
		return ErrRecordTooLarge
	}
	binary.LittleEndian.PutUint32(b.buf[start+16:start+20], uint32(payloadLen))
	sum := crc32.Update(0, castagnoli, b.buf[start:start+20])
	sum = crc32.Update(sum, castagnoli, b.buf[payloadStart:])
	binary.LittleEndian.PutUint32(b.buf[start+20:start+24], sum)

	if s.opts.Durability != DurabilityNone || len(b.buf) >= s.opts.MaxBatchBytes {
		s.cond.Signal()
	}
	return nil
}

func (s *Store) sealLocked() {
	if s.cur == nil || len(s.cur.buf) == 0 {
		return
	}
	s.queue = append(s.queue, s.cur)
	s.cur = nil
	s.cond.Signal()
}

func (s *Store) waitBatch(b *walBatch) error {
	if s.opts.Durability == DurabilityNone {
		return nil
	}
	<-b.done
	return b.err
}

func (s *Store) writeBatch(b *walBatch) error {
	n, err := s.file.Write(b.buf)
	if err != nil {
		return err
	}
	if n != len(b.buf) {
		return io.ErrShortWrite
	}
	s.walBytes.Add(int64(n))
	if s.opts.Durability == DurabilityStrict {
		return syncData(s.file)
	}
	return nil
}

func (s *Store) walWriter() {
	defer close(s.writerDone)

	for {
		s.mu.Lock()
		for len(s.queue) == 0 && s.cur == nil && !s.closed {
			s.cond.Wait()
		}
		if s.cur != nil {
			s.sealLocked()
		}
		if len(s.queue) == 0 {
			s.idleCond.Broadcast()
			s.mu.Unlock()
			return
		}
		b := s.queue[0]
		s.queue[0] = nil
		s.queue = s.queue[1:]
		s.writerBusy = true
		s.mu.Unlock()

		err := s.writeBatch(b)

		s.mu.Lock()
		b.err = err
		close(b.done)
		s.writerBusy = false
		if err != nil {
			s.failLocked(err)
			s.idleCond.Broadcast()
			s.mu.Unlock()
			return
		}
		if len(s.queue) == 0 {
			s.idleCond.Broadcast()
		}
		s.mu.Unlock()
	}
}

// failLocked makes every operation sharing a not-yet-durable batch observe the
// same write error. The store is poisoned; reopening recovers the last durable
// prefix.
func (s *Store) failLocked(err error) {
	if s.failed == nil {
		s.failed = err
	}
	if s.cur != nil {
		s.cur.err = err
		close(s.cur.done)
		s.cur = nil
	}
	for _, b := range s.queue {
		b.err = err
		close(b.done)
	}
	s.queue = nil
	s.cond.Broadcast()
}

type leaseEntry struct {
	id      string
	token   uint64
	expires int64
}

type leaseHeap []leaseEntry

func (h leaseHeap) Len() int { return len(h) }
func (h leaseHeap) Less(i, j int) bool {
	if h[i].expires != h[j].expires {
		return h[i].expires < h[j].expires
	}
	if h[i].token != h[j].token {
		return h[i].token < h[j].token
	}
	return h[i].id < h[j].id
}
func (h leaseHeap) Swap(i, j int) { h[i], h[j] = h[j], h[i] }
func (h *leaseHeap) Push(x any)   { *h = append(*h, x.(leaseEntry)) }
func (h *leaseHeap) Pop() any {
	old := *h
	n := len(old)
	x := old[n-1]
	old[n-1] = leaseEntry{}
	*h = old[:n-1]
	return x
}
