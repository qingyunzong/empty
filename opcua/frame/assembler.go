package frame

import (
	"fmt"
	"sync"
)

// Message is a fully reassembled service Message (all MSG chunks concatenated,
// with frame/security headers stripped).
type Message struct {
	ChannelID      uint32
	RequestID      uint32
	SequenceNumber uint32 // SequenceNumber of the final chunk
	ChunkCount     int
	Payload        []byte // independent copy of concatenated chunk payloads
}

// Assembler validates the per-direction SequenceNumber order and reassembles
// MSG chunks into complete Messages.
//
// It is the component that prevents proxy channel blocking: a chunk whose
// SequenceNumber is not the expected next value (gap, duplicate or a
// disordered final/abort frame) is rejected immediately with a
// *SequenceError instead of leaving a reader waiting for a missing chunk.
// An 'A' abort resets any partially assembled Message and is returned as an
// *AbortError.
//
// An Assembler is safe for concurrent use, although a proxy normally owns one
// per connection direction and feeds it from a single read goroutine.
type Assembler struct {
	lim Limits
	mu  sync.Mutex

	// channelID pins the SecureChannelId; zero accepts any channel.
	channelID uint32

	seqInit bool
	nextSeq uint32

	active    bool
	requestID uint32
	chunks    int
	payload   []byte
}

// NewAssembler creates an Assembler with the given limits. channelID may be
// zero to accept any SecureChannelId (the first secure frame still seeds the
// sequence baseline).
func NewAssembler(limits Limits, channelID uint32) *Assembler {
	return &Assembler{lim: limits.normalized(), channelID: channelID}
}

// SetChannelID pins (or unpins with 0) the expected SecureChannelId.
func (a *Assembler) SetChannelID(id uint32) {
	a.mu.Lock()
	defer a.mu.Unlock()
	a.channelID = id
}

// ChannelID returns the pinned channel id (0 means unpinned).
func (a *Assembler) ChannelID() uint32 {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.channelID
}

// Reset discards sequence baseline and any partially reassembled Message.
func (a *Assembler) Reset() {
	a.mu.Lock()
	defer a.mu.Unlock()
	a.seqInit = false
	a.nextSeq = 0
	a.active = false
	a.requestID = 0
	a.chunks = 0
	a.payload = a.payload[:0]
}

// Pending reports whether a multi-chunk Message is currently being assembled.
func (a *Assembler) Pending() bool {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.active
}

// Feed processes one validated secure-channel frame (MSG/OPN/CLO).
//
//   - OPN/CLO frames are sequence/channel checked and return (nil, nil).
//   - A MSG 'C' chunk extends the current assembly and returns (nil, nil).
//   - A MSG 'F' chunk completes and returns the *Message.
//   - A MSG 'A' chunk resets assembly and returns an *AbortError.
//   - Sequence/channel/limit violations return a wrapped sentinel error.
func (a *Assembler) Feed(f Frame) (*Message, error) {
	a.mu.Lock()
	defer a.mu.Unlock()

	if f.MessageType != TypeMessage && f.MessageType != TypeOpenSecureChannel && f.MessageType != TypeCloseSecureChannel {
		return nil, fmt.Errorf("%w: %s must be routed to the control handler", ErrNotSecureFrame, f.MessageType)
	}
	if a.channelID != 0 && f.SecureChannelID != a.channelID {
		return nil, fmt.Errorf("%w: expected %d, got %d on %s/%c",
			ErrChannelMismatch, a.channelID, f.SecureChannelID, f.MessageType, f.ChunkType)
	}

	// Strict contiguous sequence validation with UInt32 wrap. The first seen
	// frame seeds the baseline (proxies may attach after OPN consumed seqs).
	if a.seqInit && f.SequenceNumber != a.nextSeq {
		return nil, &SequenceError{
			ChannelID: f.SecureChannelID,
			Expected:  a.nextSeq,
			Got:       f.SequenceNumber,
			RequestID: f.RequestID,
		}
	}
	a.seqInit = true
	a.nextSeq = NextSequence(f.SequenceNumber)

	if f.MessageType != TypeMessage {
		return nil, nil
	}

	switch f.ChunkType {
	case ChunkIntermediate:
		if err := a.addChunkLocked(f, false); err != nil {
			a.abortAssemblyLocked()
			return nil, err
		}
		return nil, nil

	case ChunkFinal:
		if a.active && f.RequestID != a.requestID {
			a.abortAssemblyLocked()
			return nil, fmt.Errorf("%w: assembled RequestId=%d but final chunk has %d",
				ErrRequestIDMismatch, a.requestID, f.RequestID)
		}
		if err := a.addChunkLocked(f, true); err != nil {
			a.abortAssemblyLocked()
			return nil, err
		}
		count := a.chunks
		payload := append([]byte(nil), a.payload...)
		reqID := f.RequestID
		seq := f.SequenceNumber
		chID := f.SecureChannelID
		a.abortAssemblyLocked()
		return &Message{
			ChannelID:      chID,
			RequestID:      reqID,
			SequenceNumber: seq,
			ChunkCount:     count,
			Payload:        payload,
		}, nil

	case ChunkAbort:
		ab := &AbortError{
			ChannelID:      f.SecureChannelID,
			SequenceNumber: f.SequenceNumber,
			RequestID:      f.RequestID,
		}
		if f.Abort != nil {
			ab.Code = f.Abort.Code
			ab.Reason = f.Abort.Reason
		}
		a.abortAssemblyLocked()
		return nil, ab

	default:
		return nil, fmt.Errorf("%w: unknown IsFinal=%q", ErrBadChunkType, byte(f.ChunkType))
	}
}

// addChunkLocked appends f.Payload to the assembly buffer, enforcing the
// RequestId grouping and negotiated count/size limits. isFinal is true for the
// terminating F chunk.
func (a *Assembler) addChunkLocked(f Frame, isFinal bool) error {
	if !a.active {
		a.active = true
		a.requestID = f.RequestID
		a.chunks = 0
		a.payload = a.payload[:0]
	} else if f.RequestID != a.requestID {
		return fmt.Errorf("%w: chunks share RequestId=%d but frame carries %d",
			ErrRequestIDMismatch, a.requestID, f.RequestID)
	}

	newCount := a.chunks + 1
	if a.lim.MaxChunkCount > 0 && newCount > int(a.lim.MaxChunkCount) {
		return fmt.Errorf("%w: Message with RequestId=%d exceeds MaxChunkCount=%d",
			ErrChunkLimit, a.requestID, a.lim.MaxChunkCount)
	}
	if a.lim.MaxMessageSize > 0 {
		total := uint64(len(a.payload)) + uint64(len(f.Payload))
		if total > uint64(a.lim.MaxMessageSize) {
			return fmt.Errorf("%w: RequestId=%d reassembled size %d exceeds MaxMessageSize=%d",
				ErrMessageTooLarge, a.requestID, total, a.lim.MaxMessageSize)
		}
	}
	a.payload = append(a.payload, f.Payload...)
	a.chunks = newCount
	return nil
}

func (a *Assembler) abortAssemblyLocked() {
	a.active = false
	a.requestID = 0
	a.chunks = 0
	a.payload = a.payload[:0]
}
