package segmentpool

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"time"
)

// prepareSpare creates one fully allocated, zero-filled, fsynced and
// epoch-stamped file in the isolated pool namespace. It is intentionally not
// on the hot append path; the background warmer calls it ahead of time.
func (p *Pool) prepareSpare(ctx context.Context, seq uint64) (*spare, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	p.createMu.Lock()
	defer p.createMu.Unlock()

	if err := ctx.Err(); err != nil {
		return nil, err
	}
	nonce := randomNonce()
	warmPath := filepath.Join(p.poolDir, poolFileName(seq, nonce, StateWarming))
	readyPath := filepath.Join(p.poolDir, poolFileName(seq, nonce, StateReady))

	f, err := os.OpenFile(warmPath, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
	if err != nil {
		return nil, err
	}
	cleanup := func() {
		_ = f.Close()
		bestEffortRemove(warmPath)
		bestEffortRemove(readyPath)
	}

	if err := f.Truncate(p.cfg.SegmentSize); err != nil {
		cleanup()
		return nil, err
	}
	if err := preallocateSegment(f, p.cfg.SegmentSize); err != nil {
		cleanup()
		return nil, err
	}
	h := newHeader(seq, randomUint64(), headerKindActive)
	if _, err := f.WriteAt(encodeHeader(h), 0); err != nil {
		cleanup()
		return nil, err
	}
	if err := f.Sync(); err != nil {
		cleanup()
		return nil, err
	}
	if _, err := f.Seek(HeaderSize, 0); err != nil {
		cleanup()
		return nil, err
	}
	if err := ctx.Err(); err != nil {
		cleanup()
		return nil, err
	}

	// The state-tag rename is the publication point. Until it succeeds the
	// file is a warming artifact and recovery will always discard it.
	if err := os.Rename(warmPath, readyPath); err != nil {
		cleanup()
		return nil, err
	}
	if err := syncDir(p.poolDir); err != nil {
		cleanup()
		return nil, err
	}
	return &spare{
		seq: seq, nonce: nonce, path: readyPath, file: f,
		size: p.cfg.SegmentSize, header: h,
	}, nil
}

func (p *Pool) warmLoop() {
	defer close(p.warmerDone)
	for {
		p.mu.Lock()
		if p.closed {
			p.mu.Unlock()
			return
		}
		need := p.cfg.PoolTarget - len(p.ready) - len(p.warming)
		if need <= 0 {
			p.mu.Unlock()
			p.waitForWork()
			continue
		}
		seq := p.nextPrepare
		p.nextPrepare++
		p.warming[seq] = true
		p.mu.Unlock()

		s, err := p.prepareSpare(context.Background(), seq)

		p.mu.Lock()
		delete(p.warming, seq)
		if err != nil {
			p.lastWarmErr = err.Error()
			p.mu.Unlock()
			p.waitForWork()
			continue
		}
		if p.closed {
			p.mu.Unlock()
			_ = s.file.Close()
			bestEffortRemove(s.path)
			return
		}
		p.ready = append(p.ready, s)
		sortSpares(p.ready)
		p.mu.Unlock()
		p.signalWake()
	}
}

func (p *Pool) waitForWork() {
	t := time.NewTimer(p.cfg.RefillInterval)
	defer t.Stop()
	select {
	case <-p.stopCh:
	case <-p.wake:
	case <-t.C:
	}
}

func (p *Pool) String() string {
	st := p.Stats()
	return fmt.Sprintf("segmentpool{active=%d segments=%d ready=%d warming=%d}",
		st.ActiveSegment, st.Segments, st.ReadySpares, st.WarmingSpares)
}
