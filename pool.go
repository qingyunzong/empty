package segmentpool

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"
)

type segmentMeta struct {
	Seq     uint64
	Path    string
	End     int64
	Records uint64
}

type activeSegment struct {
	meta *segmentMeta
	file *os.File
}

type spare struct {
	seq    uint64
	nonce  string
	path   string
	file   *os.File
	size   int64
	header segmentHeader
}

// Stats is a point-in-time snapshot of pool activity.
type Stats struct {
	Segments           int    `json:"segments"`
	ActiveSegment      uint64 `json:"active_segment"`
	ActiveBytes        int64  `json:"active_bytes"`
	ReadySpares        int    `json:"ready_spares"`
	WarmingSpares      int    `json:"warming_spares"`
	Appends            uint64 `json:"appends"`
	BytesAppended      uint64 `json:"bytes_appended"`
	Rollovers          uint64 `json:"rollovers"`
	PrewarmedRollovers uint64 `json:"prewarmed_rollovers"`
	SyncFallbacks      uint64 `json:"sync_fallbacks"`
	LastWarmError      string `json:"last_warm_error,omitempty"`
}

// SpareInfo describes a ready prewarmed file.
type SpareInfo struct {
	Seq   uint64 `json:"seq"`
	State State  `json:"state"`
	Path  string `json:"path"`
	Size  int64  `json:"size"`
}

// Pool is a crash-safe prewarmed segment pool. It is safe for concurrent use.
type Pool struct {
	cfg     Config
	root    string
	segDir  string
	poolDir string
	lock    *dirLock

	mu       sync.Mutex
	rollMu   sync.Mutex
	createMu sync.Mutex

	active      *activeSegment
	metas       []*segmentMeta
	ready       []*spare
	warming     map[uint64]bool
	nextPrepare uint64
	closed      bool
	report      RecoveryReport

	wake       chan struct{}
	stopCh     chan struct{}
	warmerDone chan struct{}
	syncReq    chan struct{}
	syncDone   chan struct{}

	appends            uint64
	bytesAppended      uint64
	rollovers          uint64
	prewarmedRollovers uint64
	syncFallbacks      uint64
	lastWarmErr        string
}

// RolloverResult describes one segment switch. A zero-glitch switch has
// UsedPrewarmed true and SynchronousFallback false.
type RolloverResult struct {
	From                uint64        `json:"from"`
	To                  uint64        `json:"to"`
	SegmentPath         string        `json:"segment_path"`
	UsedPrewarmed       bool          `json:"used_prewarmed"`
	SynchronousFallback bool          `json:"synchronous_fallback"`
	Duration            time.Duration `json:"duration"`
}

// Position identifies one appended record.
type Position struct {
	Segment uint64 `json:"segment"`
	Offset  int64  `json:"offset"`
	Length  int    `json:"length"`
}

// Record is one replayed payload.
type Record struct {
	Segment uint64 `json:"segment"`
	Offset  int64  `json:"offset"`
	Payload []byte `json:"payload"`
}

// Open opens or creates a pool rooted at Config.Dir.
func Open(cfg Config) (*Pool, error) {
	p, _, err := OpenWithRecovery(cfg)
	return p, err
}

// OpenWithRecovery opens a pool and returns the startup recovery report.
// Damaged or orphaned pool artifacts are handled non-fatally; see the
// RecoveryReport actions.
func OpenWithRecovery(cfg Config) (*Pool, RecoveryReport, error) {
	norm, err := cfg.normalized()
	if err != nil {
		return nil, RecoveryReport{}, err
	}
	root := filepath.Clean(norm.Dir)
	segDir := filepath.Join(root, "segments")
	poolDir := filepath.Join(root, ".pool")
	if err := os.MkdirAll(segDir, 0o700); err != nil {
		return nil, RecoveryReport{}, err
	}
	if err := os.MkdirAll(poolDir, 0o700); err != nil {
		return nil, RecoveryReport{}, err
	}
	lock, err := acquireRootLock(filepath.Join(root, "LOCK"))
	if err != nil {
		return nil, RecoveryReport{}, err
	}

	st, err := recoverRoot(root, norm)
	if err != nil {
		_ = lock.release()
		return nil, RecoveryReport{}, err
	}

	p := &Pool{
		cfg:         norm,
		root:        root,
		segDir:      segDir,
		poolDir:     poolDir,
		lock:        lock,
		metas:       st.metas,
		warming:     make(map[uint64]bool),
		nextPrepare: st.nextPrepare,
		report:      st.report,
		wake:        make(chan struct{}, 1),
		stopCh:      make(chan struct{}),
		warmerDone:  make(chan struct{}),
		syncReq:     make(chan struct{}, 1),
		syncDone:    make(chan struct{}),
	}

	// Reopen prepared spare files. A spare whose size no longer matches the
	// configured segment size cannot provide a zero-glitch rollover, so it is
	// discarded and the warmer will recreate it.
	for _, c := range st.ready {
		s, loadErr := loadSpare(c, norm.SegmentSize)
		if loadErr != nil {
			reportFailure(&p.report, c.path, c.seq(), "unusable ready spare: "+loadErr.Error())
			continue
		}
		p.ready = append(p.ready, s)
	}
	sortSpares(p.ready)
	for _, s := range p.ready {
		if s.seq <= st.maxSeq {
			bestEffortRemove(s.path)
			_ = s.file.Close()
		}
	}
	p.ready = filterSpares(p.ready, func(s *spare) bool { return s.seq > st.maxSeq })

	if len(p.metas) > 0 {
		last := p.metas[len(p.metas)-1]
		if last.End < norm.SegmentSize {
			f, openErr := os.OpenFile(last.Path, os.O_RDWR, 0)
			if openErr != nil {
				_ = lock.release()
				p.closeAllReady()
				return nil, p.report.clone(), openErr
			}
			if _, seekErr := f.Seek(last.End, io.SeekStart); seekErr != nil {
				_ = f.Close()
				_ = lock.release()
				p.closeAllReady()
				return nil, p.report.clone(), seekErr
			}
			p.active = &activeSegment{meta: last, file: f}
		}
	}
	if p.active == nil {
		next := uint64(1)
		if len(p.metas) > 0 {
			next = p.metas[len(p.metas)-1].Seq + 1
		}
		if _, startErr := p.startNewActiveUnlocked(next); startErr != nil {
			_ = lock.release()
			p.closeAllReady()
			return nil, p.report.clone(), startErr
		}
	}

	// Remove any pool file that is no longer a future sequence (this can
	// happen after consuming a ready spare as the new active segment).
	for i := 0; i < len(p.ready); {
		if p.ready[i].seq <= p.active.meta.Seq {
			s := p.ready[i]
			bestEffortRemove(s.path)
			_ = s.file.Close()
			p.ready = append(p.ready[:i], p.ready[i+1:]...)
			continue
		}
		i++
	}
	sortSpares(p.ready)
	if len(p.ready) > 0 {
		want := p.active.meta.Seq + 1
		bad := false
		for _, s := range p.ready {
			if s.seq != want {
				bad = true
				break
			}
			want++
		}
		if bad {
			for _, s := range p.ready {
				_ = s.file.Close()
				bestEffortRemove(s.path)
			}
			p.ready = nil
		}
	}
	minNext := p.active.meta.Seq + 1 + uint64(len(p.ready))
	if p.nextPrepare < minNext {
		p.nextPrepare = minNext
	}
	if p.nextPrepare <= p.active.meta.Seq {
		p.nextPrepare = p.active.meta.Seq + 1
	}

	p.report.SegmentCount = len(p.metas)
	if len(p.metas) > 0 {
		p.report.MaxSeq = p.metas[len(p.metas)-1].Seq
	}

	go p.warmLoop()
	go p.syncLoop()
	return p, p.report.clone(), nil
}

func reportFailure(r *RecoveryReport, path string, seq uint64, detail string) {
	r.add(RecoveryWarning, path, seq, detail)
}

func loadSpare(c readyCandidate, segmentSize int64) (*spare, error) {
	if c.size != segmentSize {
		bestEffortRemove(c.path)
		return nil, fmt.Errorf("size %d does not match configured size %d", c.size, segmentSize)
	}
	f, err := os.OpenFile(c.path, os.O_RDWR, 0)
	if err != nil {
		return nil, err
	}
	if _, err := f.Seek(HeaderSize, io.SeekStart); err != nil {
		_ = f.Close()
		return nil, err
	}
	return &spare{seq: c.seq(), nonce: c.nonce, path: c.path, file: f, size: c.size, header: c.header}, nil
}

func (p *Pool) closeAllReady() {
	for _, s := range p.ready {
		_ = s.file.Close()
	}
	p.ready = nil
}

func sortSpares(s []*spare) {
	sort.Slice(s, func(i, j int) bool { return s[i].seq < s[j].seq })
}

func filterSpares(s []*spare, keep func(*spare) bool) []*spare {
	out := s[:0]
	for _, x := range s {
		if keep(x) {
			out = append(out, x)
		}
	}
	return out
}

func (p *Pool) startNewActiveUnlocked(seq uint64) (string, error) {
	var s *spare
	for i, candidate := range p.ready {
		if candidate.seq == seq && candidate.header.Seq == seq && candidate.file != nil {
			s = candidate
			p.ready = append(p.ready[:i], p.ready[i+1:]...)
			break
		}
	}
	var err error
	if s == nil {
		s, err = p.prepareSpare(context.Background(), seq)
		if err != nil {
			return "", err
		}
	}
	dst, err := p.publishSpare(s)
	if err != nil {
		_ = s.file.Close()
		return "", err
	}
	meta := &segmentMeta{Seq: seq, Path: dst, End: HeaderSize, Records: 0}
	p.metas = append(p.metas, meta)
	p.active = &activeSegment{meta: meta, file: s.file}
	if p.nextPrepare <= seq {
		p.nextPrepare = seq + 1
	}
	bestEffortSyncDir(p.segDir)
	bestEffortSyncDir(p.poolDir)
	return dst, nil
}

func (p *Pool) publishSpare(s *spare) (string, error) {
	dst := filepath.Join(p.segDir, segmentFileName(s.seq))
	if _, err := os.Lstat(dst); err == nil {
		return "", fmt.Errorf("segmentpool: destination %s already exists", dst)
	} else if !os.IsNotExist(err) {
		return "", err
	}
	if err := os.Rename(s.path, dst); err != nil {
		return "", err
	}
	s.path = dst
	return dst, nil
}

// Close flushes the active file, stops background workers and releases the
// root lock. Ready spares are intentionally left on disk so a restart can use
// them immediately.
func (p *Pool) Close() error {
	p.rollMu.Lock()
	defer p.rollMu.Unlock()

	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return nil
	}
	p.closed = true
	active := p.active
	ready := p.ready
	p.ready = nil
	p.mu.Unlock()

	close(p.stopCh)
	<-p.warmerDone
	<-p.syncDone

	var firstErr error
	if active != nil && active.file != nil {
		if err := active.file.Sync(); err != nil {
			firstErr = err
		}
		if err := active.file.Close(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	for _, s := range ready {
		if err := s.file.Close(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	bestEffortSyncDir(p.segDir)
	bestEffortSyncDir(p.poolDir)
	if err := p.lock.release(); err != nil && firstErr == nil {
		firstErr = err
	}
	return firstErr
}

// Append appends one record, rolling to a prewarmed spare when the active
// segment is full.
func (p *Pool) Append(payload []byte) (Position, error) {
	return p.AppendContext(context.Background(), payload)
}

// AppendContext appends one record. It is safe for concurrent callers.
func (p *Pool) AppendContext(ctx context.Context, payload []byte) (Position, error) {
	frameLen := FrameOverhead + int64(len(payload))
	if frameLen > p.cfg.dataCapacity() {
		return Position{}, ErrRecordTooLarge
	}
	for {
		p.mu.Lock()
		if p.closed {
			p.mu.Unlock()
			return Position{}, ErrClosed
		}
		active := p.active
		if active == nil {
			p.mu.Unlock()
			return Position{}, ErrClosed
		}
		if active.meta.End+frameLen <= p.cfg.SegmentSize {
			pos := Position{Segment: active.meta.Seq, Offset: active.meta.End, Length: len(payload)}
			frame := encodeFrame(payload)
			n, err := active.file.WriteAt(frame, active.meta.End)
			if err != nil {
				p.mu.Unlock()
				return Position{}, err
			}
			if int64(n) != frameLen {
				p.mu.Unlock()
				return Position{}, io.ErrShortWrite
			}
			active.meta.End += frameLen
			active.meta.Records++
			p.appends++
			p.bytesAppended += uint64(len(payload))
			if p.cfg.SyncOnAppend {
				err = active.file.Sync()
			}
			p.mu.Unlock()
			if err != nil {
				return Position{}, err
			}
			return pos, nil
		}
		from := active.meta.Seq
		p.mu.Unlock()

		if _, err := p.rolloverForAppend(ctx, from); err != nil {
			return Position{}, err
		}
	}
}

// Rollover forces a segment switch. A successful rollover that reports
// UsedPrewarmed == true and SynchronousFallback == false performs no file
// creation, truncation, zero-fill or fsync on the caller's goroutine.
func (p *Pool) Rollover() (RolloverResult, error) {
	return p.RolloverContext(context.Background())
}

// RolloverContext is Rollover with cancellation.
func (p *Pool) RolloverContext(ctx context.Context) (RolloverResult, error) {
	p.rollMu.Lock()
	defer p.rollMu.Unlock()

	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return RolloverResult{}, ErrClosed
	}
	if p.active == nil {
		p.mu.Unlock()
		return RolloverResult{}, ErrClosed
	}
	from := p.active.meta.Seq
	p.mu.Unlock()
	return p.doRollover(ctx, from)
}

func (p *Pool) rolloverForAppend(ctx context.Context, from uint64) (RolloverResult, error) {
	p.rollMu.Lock()
	defer p.rollMu.Unlock()

	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return RolloverResult{}, ErrClosed
	}
	if p.active == nil {
		p.mu.Unlock()
		return RolloverResult{}, ErrClosed
	}
	if p.active.meta.Seq != from {
		res := RolloverResult{From: from, To: p.active.meta.Seq, SegmentPath: p.active.meta.Path}
		p.mu.Unlock()
		return res, nil
	}
	p.mu.Unlock()
	return p.doRollover(ctx, from)
}

func (p *Pool) doRollover(ctx context.Context, from uint64) (RolloverResult, error) {
	start := time.Now()
	to := from + 1
	s, usedPrewarm, err := p.acquireSpare(ctx, to)
	if err != nil {
		return RolloverResult{}, err
	}
	fallback := !usedPrewarm

	p.mu.Lock()
	if p.closed {
		_ = s.file.Close()
		p.mu.Unlock()
		return RolloverResult{}, ErrClosed
	}
	if p.active == nil || p.active.meta.Seq != from {
		p.mu.Unlock()
		p.putSpareBack(s)
		return RolloverResult{From: from, To: p.currentSeq()}, nil
	}
	dst, renameErr := p.publishSpare(s)
	if renameErr != nil {
		p.mu.Unlock()
		p.putSpareBack(s)
		return RolloverResult{}, renameErr
	}
	meta := &segmentMeta{Seq: to, Path: dst, End: HeaderSize}
	p.metas = append(p.metas, meta)
	old := p.active
	p.active = &activeSegment{meta: meta, file: s.file}
	p.rollovers++
	if usedPrewarm {
		p.prewarmedRollovers++
	}
	if fallback {
		p.syncFallbacks++
	}
	p.mu.Unlock()

	if old != nil && old.file != nil {
		_ = old.file.Close()
	}
	p.signalWake()
	if p.cfg.SyncDirsOnRollover {
		_ = syncDir(p.segDir)
		_ = syncDir(p.poolDir)
	} else {
		p.signalSync()
	}
	res := RolloverResult{
		From: from, To: to, SegmentPath: dst,
		UsedPrewarmed: usedPrewarm, SynchronousFallback: fallback,
		Duration: time.Since(start),
	}
	return res, nil
}

func (p *Pool) currentSeq() uint64 {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.active == nil {
		return 0
	}
	return p.active.meta.Seq
}

func (p *Pool) putSpareBack(s *spare) {
	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		_ = s.file.Close()
		return
	}
	if s.endOffset() == HeaderSize {
		p.ready = append(p.ready, s)
		sortSpares(p.ready)
		p.mu.Unlock()
		p.signalWake()
		return
	}
	p.mu.Unlock()
	_ = s.file.Close()
	bestEffortRemove(s.path)
}

func (s *spare) endOffset() int64 {
	info, err := s.file.Stat()
	if err != nil {
		return -1
	}
	// A ready spare has no records. We verify by checking that the first frame
	// word at HeaderSize is zero.
	buf := make([]byte, 4)
	if _, err := s.file.ReadAt(buf, HeaderSize); err != nil && err != io.EOF {
		return -1
	}
	if buf[0] != 0 || buf[1] != 0 || buf[2] != 0 || buf[3] != 0 {
		return info.Size()
	}
	return HeaderSize
}

func (p *Pool) acquireSpare(ctx context.Context, seq uint64) (*spare, bool, error) {
	deadline := time.Now().Add(p.cfg.SpareWait)
	for {
		p.mu.Lock()
		if p.closed {
			p.mu.Unlock()
			return nil, false, ErrClosed
		}
		if s := p.takeReadyExactLocked(seq); s != nil {
			p.mu.Unlock()
			return s, true, nil
		}
		if len(p.ready) > 0 && p.ready[0].seq > seq && p.ready[0].endOffset() == HeaderSize {
			s := p.ready[0]
			p.ready = p.ready[1:]
			p.mu.Unlock()
			if err := p.renumberSpare(s, seq); err != nil {
				p.lastWarmError(err)
				_ = s.file.Close()
				bestEffortRemove(s.path)
				continue
			}
			return s, true, nil
		}
		warming := p.warming[seq]
		afterDeadline := time.Now().After(deadline)
		fallback := !p.cfg.RequirePrewarmed && afterDeadline && !warming
		if fallback {
			p.warming[seq] = true
			if p.nextPrepare <= seq {
				p.nextPrepare = seq + 1
			}
		}
		p.mu.Unlock()

		if fallback {
			s, err := p.prepareSpare(ctx, seq)
			p.mu.Lock()
			delete(p.warming, seq)
			p.mu.Unlock()
			if err != nil {
				p.lastWarmError(err)
				return nil, false, err
			}
			return s, false, nil
		}
		if afterDeadline && p.cfg.RequirePrewarmed && !warming {
			return nil, false, ErrNoSpare
		}

		wait := 5 * time.Millisecond
		if !afterDeadline {
			remaining := time.Until(deadline)
			if remaining < wait {
				wait = remaining
			}
		}
		if wait <= 0 {
			wait = time.Millisecond
		}
		t := time.NewTimer(wait)
		select {
		case <-ctx.Done():
			t.Stop()
			return nil, false, ctx.Err()
		case <-p.stopCh:
			t.Stop()
			return nil, false, ErrClosed
		case <-p.wake:
			t.Stop()
		case <-t.C:
		}
	}
}

func (p *Pool) takeReadyExactLocked(seq uint64) *spare {
	for i, s := range p.ready {
		if s.seq != seq {
			continue
		}
		p.ready = append(p.ready[:i], p.ready[i+1:]...)
		return s
	}
	return nil
}

func (p *Pool) renumberSpare(s *spare, seq uint64) error {
	p.createMu.Lock()
	defer p.createMu.Unlock()

	h := newHeader(seq, randomUint64(), headerKindActive)
	if _, err := s.file.WriteAt(encodeHeader(h), 0); err != nil {
		return err
	}
	if err := s.file.Sync(); err != nil {
		return err
	}
	dst := filepath.Join(p.poolDir, poolFileName(seq, s.nonce, StateReady))
	if err := os.Rename(s.path, dst); err != nil {
		return err
	}
	s.path = dst
	s.seq = seq
	s.header = h
	bestEffortSyncDir(p.poolDir)
	return nil
}

func (p *Pool) lastWarmError(err error) {
	p.mu.Lock()
	if err != nil {
		p.lastWarmErr = err.Error()
	}
	p.mu.Unlock()
}

func (p *Pool) signalWake() {
	select {
	case p.wake <- struct{}{}:
	default:
	}
}

func (p *Pool) signalSync() {
	select {
	case p.syncReq <- struct{}{}:
	default:
	}
}

func (p *Pool) syncLoop() {
	defer close(p.syncDone)
	for {
		select {
		case <-p.syncReq:
			bestEffortSyncDir(p.segDir)
			bestEffortSyncDir(p.poolDir)
		case <-p.stopCh:
			select {
			case <-p.syncReq:
			default:
			}
			bestEffortSyncDir(p.segDir)
			bestEffortSyncDir(p.poolDir)
			return
		}
	}
}

// WaitForReady waits until at least n ready spares exist or ctx is done.
func (p *Pool) WaitForReady(ctx context.Context, n int) error {
	for {
		p.mu.Lock()
		if p.closed {
			p.mu.Unlock()
			return ErrClosed
		}
		if len(p.ready) >= n {
			p.mu.Unlock()
			return nil
		}
		p.mu.Unlock()
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-p.stopCh:
			return ErrClosed
		case <-time.After(p.cfg.RefillInterval):
		}
	}
}

// Stats returns a consistent snapshot.
func (p *Pool) Stats() Stats {
	p.mu.Lock()
	defer p.mu.Unlock()
	st := Stats{
		Segments:           len(p.metas),
		ReadySpares:        len(p.ready),
		WarmingSpares:      len(p.warming),
		Appends:            p.appends,
		BytesAppended:      p.bytesAppended,
		Rollovers:          p.rollovers,
		PrewarmedRollovers: p.prewarmedRollovers,
		SyncFallbacks:      p.syncFallbacks,
		LastWarmError:      p.lastWarmErr,
	}
	if p.active != nil {
		st.ActiveSegment = p.active.meta.Seq
		st.ActiveBytes = p.active.meta.End - HeaderSize
	}
	return st
}

// Recovery returns the startup recovery report.
func (p *Pool) Recovery() RecoveryReport {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.report.clone()
}

// Spares returns the current ready pool entries, sorted by sequence.
func (p *Pool) Spares() []SpareInfo {
	p.mu.Lock()
	defer p.mu.Unlock()
	out := make([]SpareInfo, 0, len(p.ready))
	for _, s := range p.ready {
		out = append(out, SpareInfo{Seq: s.seq, State: StateReady, Path: s.path, Size: s.size})
	}
	return out
}

// Sync fsyncs the active segment and both directories.
func (p *Pool) Sync() error {
	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return ErrClosed
	}
	if p.active == nil {
		p.mu.Unlock()
		return nil
	}
	err := p.active.file.Sync()
	p.mu.Unlock()
	if err != nil {
		return err
	}
	if err := syncDir(p.segDir); err != nil {
		return err
	}
	return syncDir(p.poolDir)
}

// Replay iterates committed records in sequence order. It snapshots the
// visible record boundary before reading, so concurrent appends after the
// snapshot are not included.
func (p *Pool) Replay(fn func(Record) error) error {
	p.mu.Lock()
	if p.closed {
		p.mu.Unlock()
		return ErrClosed
	}
	type snap struct {
		seq  uint64
		path string
		end  int64
	}
	snaps := make([]snap, 0, len(p.metas))
	for _, m := range p.metas {
		snaps = append(snaps, snap{seq: m.Seq, path: m.Path, end: m.End})
	}
	p.mu.Unlock()

	sort.Slice(snaps, func(i, j int) bool { return snaps[i].seq < snaps[j].seq })
	for _, s := range snaps {
		f, err := os.Open(s.path)
		if err != nil {
			return err
		}
		err = readFrames(f, HeaderSize, s.end, func(off int64, payload []byte) error {
			return fn(Record{Segment: s.seq, Offset: off, Payload: payload})
		})
		closeErr := f.Close()
		if err != nil {
			return err
		}
		if closeErr != nil {
			return closeErr
		}
	}
	return nil
}

func readFrames(r io.ReaderAt, start, end int64, fn func(off int64, payload []byte) error) error {
	header := make([]byte, frameHeaderLen)
	off := start
	for off+frameHeaderLen <= end {
		if _, err := r.ReadAt(header, off); err != nil {
			if err == io.EOF || err == io.ErrUnexpectedEOF {
				return nil
			}
			return err
		}
		if header[0] == 0 && header[1] == 0 && header[2] == 0 && header[3] == 0 {
			return nil
		}
		length, wantCRC, err := decodeFrameHeader(header)
		if err != nil {
			return err
		}
		if int64(length) > end-off-frameHeaderLen {
			return io.ErrUnexpectedEOF
		}
		payload := make([]byte, int(length))
		if length > 0 {
			if _, err := r.ReadAt(payload, off+frameHeaderLen); err != nil {
				return err
			}
		}
		if frameCRC(payload) != wantCRC {
			return fmt.Errorf("segmentpool: record checksum mismatch at offset %d", off)
		}
		if err := fn(off, payload); err != nil {
			return err
		}
		off += frameHeaderLen + int64(length)
	}
	return nil
}

func randomUint64() uint64 {
	var b [8]byte
	if _, err := rand.Read(b[:]); err == nil {
		var v uint64
		for i := 0; i < 8; i++ {
			v = v<<8 | uint64(b[i])
		}
		return v
	}
	return uint64(time.Now().UnixNano())
}

func randomNonce() string {
	var b [10]byte
	if _, err := rand.Read(b[:]); err != nil {
		return fmt.Sprintf("%010x", uint64(time.Now().UnixNano()))
	}
	return hex.EncodeToString(b[:])
}
