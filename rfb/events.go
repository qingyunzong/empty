package rfb

// RFB server message type numbers (RFC 6143 section 7).
const (
	MsgFramebufferUpdate   = 0
	MsgSetColourMapEntries = 1
)

// Encoding type numbers handled by this package.
const (
	EncRaw      int32 = 0
	EncCopyRect int32 = 1
	EncRRE      int32 = 2
	EncHextile  int32 = 5
	EncZRLE     int32 = 16
)

// Event is a validated, fully framed protocol element. The concrete type is
// *RectEvent, *FramebufferUpdateEvent or *ColourMapEvent.
type Event interface {
	eventMarker()
}

// FramebufferUpdateEvent marks the boundary of one complete FramebufferUpdate
// message and is emitted after all of its rectangles.
type FramebufferUpdateEvent struct {
	UpdateID   uint64 // monotonic per decoder, starts at 1
	Count      int    // number of rectangles carried by the message
	HasPadding bool   // true if the reserved padding byte was non-zero
}

func (*FramebufferUpdateEvent) eventMarker() {}

// RectEvent is one validated rectangle within a FramebufferUpdate.
type RectEvent struct {
	UpdateID uint64
	Index    int // zero-based rectangle index inside the update
	X        uint16
	Y        uint16
	Width    uint16
	Height   uint16
	Encoding int32

	// Exactly one detail field is populated according to Encoding.
	CopyRect *CopyRectInfo
	RRE      *RREInfo
	Hextile  *HextileInfo
	ZRLE     *ZRLEInfo
	Raw      *RawInfo
}

func (*RectEvent) eventMarker() {}

// CopyRectInfo is the validated source position of a CopyRect rectangle.
type CopyRectInfo struct {
	SrcX uint16
	SrcY uint16
}

// RREInfo reports the validated sub-rectangle counts of an RRE rectangle.
// Pixel values are not retained by the audit validator.
type RREInfo struct {
	Subrects int // number of sub-rectangles, 0 means a single background fill
}

// HextileInfo reports tile statistics of a validated Hextile rectangle.
type HextileInfo struct {
	Tiles    int // number of 16x16 tiles covered
	Subrects int // total sub-rectangles across tiles
	RawTiles int // tiles carried as raw pixels
}

// ZRLEInfo reports the carrier and inflated sizes of a validated ZRLE
// rectangle. TileStream is only populated when Config.CapturePayloads is on.
type ZRLEInfo struct {
	CompressedSize int
	InflatedSize   int
	Tiles          int
	Subrects       int
	RawTiles       int
	TileStream     []byte // copy of the validated inflated bytes, if captured
}

// RawInfo carries a raw rectangle. Pixels are only retained when
// Config.CapturePayloads is enabled.
type RawInfo struct {
	Bytes  int
	Pixels []byte // copy of the pixel payload, if captured
}

// ColourMapEvent is a validated SetColourMapEntries message.
type ColourMapEvent struct {
	FirstColour uint16
	Count       int // number of RGB entries
	Bytes       int // validated payload length (6 * Count)
}

func (*ColourMapEvent) eventMarker() {}
