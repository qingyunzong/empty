// Package nsqcodec implements a bounded, streaming codec for the NSQ V2
// TCP wire protocol.
//
// It decodes the four-byte "  V2" magic (0x20 0x20 0x56 0x32), the text
// command stream sent by clients (IDENTIFY, PUB, MPUB, RDY, FIN, REQ, SUB,
// NOP, CLS, ...) and the length-prefixed binary frames sent by nsqd
// (FrameResponse / FrameError / FrameMessage). It also decodes the nested
// MPUB container and the fixed 16-byte MessageID carried by MESSAGE frames
// and FIN/REQ commands.
//
// # Safety model
//
// Every length declaration is checked against Config.MaxFrameSize (default
// DefaultMaxFrameSize = 16 MiB) before any payload buffer is allocated.
// A uint32 length with the high bit set (the wire form of a negative int32
// length) or any oversized declaration is rejected with ErrFrameTooLarge
// without allocating the declared amount. MPUB counts and per-message
// lengths are bounds-checked against the enclosing outer body: a count or
// a length sum that crosses the outer boundary yields ErrMPUBCount /
// ErrMPUBBounds instead of an out-of-bounds read or a count-sized
// allocation. MessageID fields are always consumed as exactly 16 bytes.
//
// # Streaming and chunk equivalence
//
// Decoder pulls records from an io.Reader (for example a net.Conn) and
// Stream accepts arbitrary chunks through Feed. Both drive the same
// state machine, so feeding a stream one byte at a time produces records
// identical to feeding it in bulk (covered by TestByteSplitEquivalence).
//
// # Ownership contract
//
// Record byte slices are zero-copy views into the decoder's reusable
// internal buffers. A returned Record is valid until the next Decoder.Next
// / Stream.Decode call; call Record.Clone to retain a record beyond that.
//
// # Concurrency
//
// A Decoder or Stream is bound to one byte stream and one goroutine, as
// required by protocol ordering. The package has no mutable package-level
// state; all standalone helpers (ParseMPUB, ValidateMPUB, ParseMessageID
// and every Encode* function) are safe for concurrent use.
package nsqcodec
