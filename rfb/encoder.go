package rfb

import (
	"bytes"
	"compress/zlib"
)

// RectInput describes one rectangle to encode. Exactly one payload field must
// be set, matching Encoding. All geometry is validated against the encoder's
// Config before any bytes are emitted.
type RectInput struct {
	X        uint16
	Y        uint16
	Width    uint16
	Height   uint16
	Encoding int32

	// CopyRect.
	SrcX uint16
	SrcY uint16

	// Raw: length must equal Width*Height*BytesPerPixel.
	RawPixels []byte

	// RRE: background pixel followed by Subrects entries, each
	// BytesPerPixel+8 bytes.
	RREBackground []byte
	RRESubrects   []byte

	// Hextile: pre-validated tile stream in RFC 6143 wire layout.
	HextileTiles []byte

	// ZRLE: pre-inflated tile stream in RFC 6143 wire layout; the encoder
	// performs the zlib compression and emits the 4-byte carrier length.
	ZRLETileStream []byte
}

// Encoder produces bounded, spec-compliant server messages. It is immutable
// after construction and therefore safe for concurrent use.
type Encoder struct {
	cfg Config
}

// NewEncoder builds an encoder from a normalized configuration.
func NewEncoder(cfg Config) (*Encoder, error) {
	if err := normalizeConfig(&cfg); err != nil {
		return nil, err
	}
	return &Encoder{cfg: cfg}, nil
}

func putU16(b []byte, v uint16) {
	b[0] = byte(v >> 8)
	b[1] = byte(v)
}

func putU32(b []byte, v uint32) {
	b[0] = byte(v >> 24)
	b[1] = byte(v >> 16)
	b[2] = byte(v >> 8)
	b[3] = byte(v)
}

func putI32(b []byte, v int32) { putU32(b, uint32(v)) }

// AppendFramebufferUpdate appends a complete FramebufferUpdate message to dst.
func (e *Encoder) AppendFramebufferUpdate(dst []byte, rects []RectInput) ([]byte, error) {
	if len(rects) == 0 || len(rects) > e.cfg.MaxRectangles {
		return nil, wrap(ErrLimitExceeded, "rectangle count out of range")
	}
	dst = append(dst, MsgFramebufferUpdate, 0, 0, 0)
	putU16(dst[len(dst)-2:], uint16(len(rects)))
	for i := range rects {
		var err error
		dst, err = e.appendRect(dst, &rects[i])
		if err != nil {
			return nil, err
		}
	}
	return dst, nil
}

func (e *Encoder) appendRect(dst []byte, r *RectInput) ([]byte, error) {
	if r.Width == 0 || r.Height == 0 {
		return nil, wrap(ErrMalformed, "zero-area rectangle")
	}
	if err := checkGeometry(e.cfg, r.X, r.Y, r.Width, r.Height); err != nil {
		return nil, err
	}
	dst = append(dst, make([]byte, 12)...)
	base := len(dst) - 12
	putU16(dst[base:], r.X)
	putU16(dst[base+2:], r.Y)
	putU16(dst[base+4:], r.Width)
	putU16(dst[base+6:], r.Height)
	putI32(dst[base+8:], r.Encoding)

	switch r.Encoding {
	case EncRaw:
		need, ok := mulChecked(uint64(r.Width), uint64(r.Height))
		if !ok {
			return nil, wrap(ErrGeometryOverflow, "raw pixel count")
		}
		need, ok = mulChecked(need, uint64(e.cfg.BytesPerPixel))
		if !ok || need > e.cfg.MaxBuffered {
			return nil, wrap(ErrLimitExceeded, "raw payload exceeds cap")
		}
		if uint64(len(r.RawPixels)) != need {
			return nil, wrap(ErrMalformed, "RawPixels length mismatch")
		}
		return append(dst, r.RawPixels...), nil

	case EncCopyRect:
		if err := checkGeometry(e.cfg, r.SrcX, r.SrcY, r.Width, r.Height); err != nil {
			return nil, err
		}
		dst = append(dst, 0, 0, 0, 0)
		putU16(dst[len(dst)-4:], r.SrcX)
		putU16(dst[len(dst)-2:], r.SrcY)
		return dst, nil

	case EncRRE:
		return e.encodeRRE(dst, r)

	case EncHextile:
		if _, err := walkHextileForEncode(r.HextileTiles, r.Width, r.Height, e.cfg); err != nil {
			return nil, err
		}
		return append(dst, r.HextileTiles...), nil

	case EncZRLE:
		return e.encodeZRLE(dst, r)

	default:
		return nil, wrap(ErrUnsupportedEncoding, "unknown rectangle encoding id")
	}
}

func (e *Encoder) encodeRRE(dst []byte, r *RectInput) ([]byte, error) {
	if len(r.RREBackground) != e.cfg.BytesPerPixel {
		return nil, wrap(ErrMalformed, "RRE background pixel length mismatch")
	}
	per := e.cfg.BytesPerPixel + 8
	if len(r.RRESubrects)%per != 0 {
		return nil, wrap(ErrMalformed, "RRE subrect stream not a multiple of entry size")
	}
	count := len(r.RRESubrects) / per
	if count > e.cfg.MaxSubrects {
		return nil, wrap(ErrLimitExceeded, "RRE subrectangle count exceeds cap")
	}
	total := uint64(4 + e.cfg.BytesPerPixel + len(r.RRESubrects))
	if total > e.cfg.MaxRRESize || total > e.cfg.MaxBuffered {
		return nil, wrap(ErrLimitExceeded, "RRE substream exceeds carrier cap")
	}
	for i := 0; i < count; i++ {
		s := r.RRESubrects[i*per:]
		x, y := putReadU16(s[e.cfg.BytesPerPixel:]), putReadU16(s[e.cfg.BytesPerPixel+2:])
		w, h := putReadU16(s[e.cfg.BytesPerPixel+4:]), putReadU16(s[e.cfg.BytesPerPixel+6:])
		if w == 0 || h == 0 || uint32(x)+uint32(w) > uint32(r.Width) ||
			uint32(y)+uint32(h) > uint32(r.Height) {
			return nil, wrap(ErrOutsideViewport, "RRE subrectangle escapes parent rectangle")
		}
	}
	dst = append(dst, 0, 0, 0, 0)
	putU32(dst[len(dst)-4:], uint32(count))
	dst = append(dst, r.RREBackground...)
	return append(dst, r.RRESubrects...), nil
}

func putReadU16(b []byte) uint16 { return uint16(b[0])<<8 | uint16(b[1]) }

func (e *Encoder) encodeZRLE(dst []byte, r *RectInput) ([]byte, error) {
	cpp := e.cfg.BytesPerPixel
	if cpp > 3 {
		cpp = 3
	}
	if _, err := walkZRLETiles(r.ZRLETileStream, r.Width, r.Height, cpp, e.cfg.MaxSubrects); err != nil {
		return nil, err
	}
	var buf bytes.Buffer
	zw, err := zlib.NewWriterLevel(&buf, zlib.BestSpeed)
	if err != nil {
		return nil, wrap(ErrMalformed, "zlib writer init failed: "+err.Error())
	}
	if _, err := zw.Write(r.ZRLETileStream); err != nil {
		return nil, wrap(ErrMalformed, "zlib write failed: "+err.Error())
	}
	if err := zw.Close(); err != nil {
		return nil, wrap(ErrMalformed, "zlib close failed: "+err.Error())
	}
	compressed := buf.Bytes()
	if uint64(len(compressed)) > e.cfg.MaxZRLECompressed ||
		uint64(len(compressed)) > e.cfg.MaxBuffered {
		return nil, wrap(ErrLimitExceeded, "ZRLE carrier exceeds compressed cap")
	}
	dst = append(dst, 0, 0, 0, 0)
	putU32(dst[len(dst)-4:], uint32(len(compressed)))
	return append(dst, compressed...), nil
}

// AppendSetColourMapEntries appends a SetColourMapEntries message. rgb must
// contain count triples of big-endian uint16 channels (6 bytes per entry).
func (e *Encoder) AppendSetColourMapEntries(dst []byte, firstColour uint16, rgb []byte) ([]byte, error) {
	if len(rgb) == 0 || len(rgb)%6 != 0 {
		return nil, wrap(ErrMalformed, "colour map payload must be 6-byte RGB entries")
	}
	count := len(rgb) / 6
	if count > e.cfg.MaxColourMapEntries {
		return nil, wrap(ErrLimitExceeded, "colour map entries exceed cap")
	}
	if uint32(firstColour)+uint32(count) > uint32(maxColourMapIndex) {
		return nil, wrap(ErrGeometryOverflow, "colour map index range exceeds 16 bits")
	}
	if uint64(len(rgb)) > e.cfg.MaxBuffered {
		return nil, wrap(ErrLimitExceeded, "colour map payload exceeds buffer cap")
	}
	dst = append(dst, MsgSetColourMapEntries, 0, 0, 0, 0, 0)
	putU16(dst[len(dst)-4:], firstColour)
	putU16(dst[len(dst)-2:], uint16(count))
	return append(dst, rgb...), nil
}
