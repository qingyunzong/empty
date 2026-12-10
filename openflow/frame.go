package openflow

import "io"

// Frame is one decoded OpenFlow 1.3 message.
//
// Raw contains the exact on-wire bytes (8-byte header plus body). For
// reassembled multipart messages Raw is a freshly synthesised frame whose
// body is the concatenation of every fragment body; MP is then populated. The
// backing array of Raw is owned by the Frame and must not be retained after
// Release.
type Frame struct {
	// Type is the ofp_header type field (OFPT_*).
	Type uint8
	// XID is the transaction id shared by all fragments of one multipart
	// exchange.
	XID uint32
	// Raw is the complete frame, including the 8-byte OpenFlow header.
	Raw []byte
	// Body is Raw[8:].
	Body []byte
	// MP is non-nil when this frame is a completed multipart exchange.
	MP *Multipart
	// Err holds a non-fatal structural error found while validating the frame
	// or any of its fragments. Frames with Err set are still delivered so an
	// audit bridge can log the anomaly; framing itself remains intact.
	Err error
}

// Multipart describes a fully reassembled OFPT_MULTIPART_REQUEST/REPLY.
type Multipart struct {
	// MPType is the OFPMP_* selector from the 16-byte multipart header.
	MPType uint16
	// Flags of the terminating fragment; a completed exchange always lacks
	// OFPMPF_MORE.
	Flags uint16
	// Fragments is the number of wire frames that carried the exchange.
	Fragments int
}

// Release returns any large buffers backing the frame to the reader pools. It
// is safe to call on a nil pointer and may be omitted entirely; the garbage
// collector then reclaims the memory normally.
func (f *Frame) Release() {
	if f == nil {
		return
	}
	if f.MP != nil && cap(f.Raw) > HeaderLen {
		mpPool.Put(f.Raw[:cap(f.Raw)])
	}
	f.Raw = nil
	f.Body = nil
	f.MP = nil
	f.Err = nil
}

// Option configures a Reader.
type Option func(*Reader)

// WithMaxMultipartBytes caps the reassembled body size of a single multipart
// exchange. The hard ceiling is HardMultipartLimit; larger values are clamped.
func WithMaxMultipartBytes(n int) Option {
	return func(r *Reader) {
		if n <= 0 || n > HardMultipartLimit {
			n = HardMultipartLimit
		}
		r.maxMPBytes = n
	}
}

// WithMaxFragments caps the number of fragments accepted for one multipart
// exchange.
func WithMaxFragments(n int) Option {
	return func(r *Reader) {
		if n <= 0 {
			n = defaultMaxFragments
		}
		r.maxFragments = n
	}
}

// WithLenientOXM accepts structurally valid but unrecognised standard OXM
// fields instead of returning ErrOXMUnknown.
func WithLenientOXM() Option {
	return func(r *Reader) { r.lenientOXM = true }
}

// WithLenientVersion accepts frames whose version field is not 4. Everything
// else is still parsed as OpenFlow 1.3.
func WithLenientVersion() Option {
	return func(r *Reader) { r.lenientVersion = true }
}

const (
	defaultMaxMPBytes   = 4 << 20 // 4 MiB per open exchange.
	defaultMaxFragments = 1 << 16
	// HardMultipartLimit is the absolute per-exchange ceiling; together with
	// the bounded 64 KiB read buffer and the single open exchange per reader it
	// keeps peak working memory well below the 16 MiB audit budget.
	HardMultipartLimit = 8 << 20
	readBufferMin      = 4096
	readBufferMax      = MaxFrameLen
)

var mpPool = makeBytePool()

type bytePool struct{ c chan []byte }

func makeBytePool() bytePool { return bytePool{c: make(chan []byte, 32)} }

func (p bytePool) Get(size int) []byte {
	select {
	case b := <-p.c:
		if cap(b) >= size {
			return b[:size]
		}
	default:
	}
	return make([]byte, size)
}

func (p bytePool) Put(b []byte) {
	select {
	case p.c <- b:
	default:
	}
}

// Reader decodes an OpenFlow 1.3 byte stream. A Reader is bound to one TCP
// direction; use two Readers (and two Writers) for the two directions of a
// switch/controller connection. Methods are not safe for concurrent use, but
// distinct Readers have no shared mutable state and may run in parallel.
type Reader struct {
	src io.Reader
	buf []byte

	maxMPBytes     int
	maxFragments   int
	lenientOXM     bool
	lenientVersion bool

	mpOpen      bool
	mpType      uint8
	mpXID       uint32
	mpSelector  uint16
	mpFragments int
	mpBody      []byte
	mpErr       error
}

// NewReader constructs a streaming decoder over r.
func NewReader(r io.Reader, opts ...Option) *Reader {
	rd := &Reader{
		src:          r,
		buf:          make([]byte, 0, readBufferMin),
		maxMPBytes:   defaultMaxMPBytes,
		maxFragments: defaultMaxFragments,
	}
	for _, opt := range opts {
		opt(rd)
	}
	return rd
}

// Reset drops every buffered and partially reassembled byte and rebinds the
// reader to r. It releases pooled memory immediately.
func (r *Reader) Reset(src io.Reader) {
	r.dropMP()
	r.buf = r.buf[:0]
	r.src = src
}

// Close releases all retained buffers. The Reader must not be used afterwards.
func (r *Reader) Close() error {
	r.dropMP()
	r.buf = nil
	return nil
}

func (r *Reader) dropMP() {
	if r.mpBody != nil && cap(r.mpBody) > HeaderLen {
		mpPool.Put(r.mpBody[:cap(r.mpBody)])
	}
	r.mpBody = nil
	r.mpOpen = false
	r.mpFragments = 0
	r.mpErr = nil
}
