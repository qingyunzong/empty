package rfb

import "sync"

// Parser phases. The state machine advances one transition per pump
// iteration and never performs work that has to be rolled back when a chunk
// ends, which is what makes byte-at-a-time feeding equivalent to whole-message
// feeding.
const (
	phMsg = iota
	phFBHeader
	phCMHeader
	phCMData
	phRectHeader
	phRaw
	phCopyRect
	phRREHeader
	phRRESubs
	phHextile
	phZRLEHeader
	phZRLEData
)

// Hextile sub-states inside phHextile.
const (
	htMask = iota
	htRaw
	htBgFg
	htSubCount
	htSub
)

// Decoder incrementally parses a server-to-client RFB byte stream. It is safe
// for concurrent use: Feed/Reset/Buffered are guarded by a single mutex.
type Decoder struct {
	mu  sync.Mutex
	cfg Config

	buf []byte // retained undecoded bytes
	off int    // consumed prefix length within buf

	phase int

	poisoned bool
	hardErr  error

	// FramebufferUpdate bookkeeping.
	updateID   uint64
	rectTotal  int
	rectIndex  int
	hasPadding bool
	cur        RectEvent

	// RRE / generic run-length slot.
	runLeft int
	rreSubs int

	// Hextile.
	ht      htState
	htStats HextileInfo

	// SetColourMapEntries.
	cmFirst uint16
	cmCount int
	cmLeft  int

	// ZRLE carrier run length.
	zrleLeft int
}

type htState struct {
	phase    int
	tileX    int
	tileY    int
	tileW    int
	tileH    int
	mask     byte
	rawTiles int
	subCount int
	bgFgLeft int
	rawLeft  int
}

// NewDecoder builds a decoder from a normalized configuration.
func NewDecoder(cfg Config) (*Decoder, error) {
	if err := normalizeConfig(&cfg); err != nil {
		return nil, err
	}
	return &Decoder{cfg: cfg, phase: phMsg}, nil
}

// Reset returns the decoder to its initial phase without changing the config.
func (d *Decoder) Reset() {
	d.mu.Lock()
	d.resetLocked()
	d.mu.Unlock()
}

func (d *Decoder) resetLocked() {
	d.buf = nil
	d.off = 0
	d.phase = phMsg
	d.poisoned = false
	d.hardErr = nil
	d.rectTotal = 0
	d.rectIndex = 0
	d.hasPadding = false
	d.ht = htState{}
	d.htStats = HextileInfo{}
	d.runLeft = 0
	d.rreSubs = 0
	d.cmLeft = 0
}

// Buffered reports how many undecoded wire bytes are currently retained.
func (d *Decoder) Buffered() int {
	d.mu.Lock()
	n := len(d.buf) - d.off
	d.mu.Unlock()
	return n
}

// Feed appends chunk to the internal buffer and pumps the state machine,
// returning every event that becomes complete. Incomplete messages simply wait
// for the next Feed; a non-nil error is permanent and poisons the decoder
// until Reset.
func (d *Decoder) Feed(chunk []byte) (events []Event, err error) {
	d.mu.Lock()
	defer d.mu.Unlock()

	if d.poisoned {
		return nil, d.hardErr
	}

	if len(chunk) > 0 {
		pending := uint64(len(d.buf) - d.off)
		total := pending + uint64(len(chunk))
		if total > d.cfg.MaxBuffered {
			return nil, d.fail(wrap(ErrBufferLimitExceeded, "retaining chunk would exceed MaxBuffered"))
		}
		if d.off > 0 {
			// Compact the consumed prefix into an exact-size buffer so no
			// backing array can grow beyond the post-append retained length.
			tail := make([]byte, pending, total)
			copy(tail, d.buf[d.off:])
			d.buf = tail
			d.off = 0
		}
		if uint64(cap(d.buf)) < total {
			// First append ever, or a grown message: allocate exactly total so
			// the runtime's growth heuristic cannot overshoot the hard cap.
			grown := make([]byte, total, total)
			copy(grown, d.buf)
			copy(grown[pending:], chunk)
			d.buf = grown
		} else {
			d.buf = append(d.buf, chunk...)
		}
	}

	for {
		more, evts, perr := d.step()
		events = append(events, evts...)
		if perr != nil {
			return events, d.fail(perr)
		}
		if !more {
			return events, nil
		}
	}
}

// End must be called once when no more bytes will arrive. It reports
// ErrTruncated if a message is partially buffered.
func (d *Decoder) End() error {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.poisoned {
		return d.hardErr
	}
	if len(d.buf)-d.off > 0 || d.phase != phMsg {
		return wrap(ErrTruncated, "stream ended inside an RFB message")
	}
	return nil
}

func (d *Decoder) fail(err error) error {
	d.poisoned = true
	d.hardErr = err
	return err
}
