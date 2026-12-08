package pgwire

// Frame is one decoded wire frame.
//
// Payload aliases parser-owned memory. It remains valid until the next
// parser call (Stream.Scan/Write/Reset, or Decoder.Next/Write/Reset); copy
// the bytes if they must outlive it.
type Frame struct {
	// Tag is the message type byte for KindLabeled frames; TagStartup for
	// KindStartup and KindNegotiation frames.
	Tag Tag
	// Kind classifies the framing of this frame.
	Kind FrameKind
	// Payload is the message body excluding the tag and the 4-byte length
	// word. For KindNegotiation it holds the single response byte.
	Payload []byte
}

// StartupCode returns the protocol/request code stored in the first four
// payload bytes of an untyped startup frame. It returns 0 for other frame
// kinds or truncated bodies.
func (f Frame) StartupCode() uint32 {
	if f.Kind != KindStartup || len(f.Payload) < 4 {
		return 0
	}
	return uint32(f.Payload[0])<<24 | uint32(f.Payload[1])<<16 |
		uint32(f.Payload[2])<<8 | uint32(f.Payload[3])
}
