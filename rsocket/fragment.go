package rsocket

import (
	"fmt"
	"sync"
)

type fragmentState struct {
	first        *Frame
	data         []byte
	count        int
	messageBytes int
}

// Reassembler joins RSocket FOLLOW fragment sequences for one connection. Each
// stream identifier has at most one active sequence. Memory and fragment count
// are bounded by ReassemblyConfig.
type Reassembler struct {
	mu     sync.Mutex
	cfg    ReassemblyConfig
	states map[uint32]*fragmentState
	used   int
}

// NewReassembler creates a bounded fragment reassembler.
func NewReassembler(cfg ReassemblyConfig) *Reassembler {
	return &Reassembler{
		cfg:    cfg.normalize(),
		states: make(map[uint32]*fragmentState),
	}
}

// MemoryBytes returns the number of bytes currently held in reassembly buffers.
func (r *Reassembler) MemoryBytes() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.used
}

// Push consumes one decoded raw frame. It returns a complete logical frame when
// a fragment sequence ends, or nil when the frame is part of an open sequence.
// A non-fragmented frame is returned unchanged.
func (r *Reassembler) Push(frame *Frame) (*Frame, error) {
	if frame == nil {
		return nil, ErrInvalidFrameBody
	}

	r.mu.Lock()
	defer r.mu.Unlock()

	state := r.states[frame.StreamID]
	follows := frame.Flags&FlagFollow != 0

	if state == nil {
		if !follows {
			return frame, nil
		}

		first := cloneFrame(frame)
		data := cloneBytes(frame.Data)
		first.Data = nil
		messageBytes := len(first.Metadata) + len(data)
		if messageBytes > r.cfg.MaxMessageBytes || 1 > r.cfg.MaxFragments {
			return nil, &FragmentError{StreamID: frame.StreamID, Reason: ErrFragmentBudget}
		}
		r.states[frame.StreamID] = &fragmentState{
			first:        first,
			data:         data,
			count:        1,
			messageBytes: messageBytes,
		}
		r.used += messageBytes
		return nil, nil
	}

	chunk := frame.Data
	nextCount := state.count + 1
	nextBytes := state.messageBytes + len(chunk)
	if nextCount > r.cfg.MaxFragments || nextBytes > r.cfg.MaxMessageBytes {
		r.used -= state.messageBytes
		delete(r.states, frame.StreamID)
		return nil, &FragmentError{StreamID: frame.StreamID, Reason: ErrFragmentBudget}
	}

	state.data = append(state.data, chunk...)
	state.count = nextCount
	state.messageBytes = nextBytes
	r.used += len(chunk)

	if follows {
		return nil, nil
	}

	result := state.first
	result.Data = state.data
	result.Flags &^= FlagFollow
	r.used -= state.messageBytes
	delete(r.states, frame.StreamID)
	return result, nil
}

// Finish returns ErrFragmentUnclosed if any stream has an incomplete sequence.
func (r *Reassembler) Finish() error {
	r.mu.Lock()
	defer r.mu.Unlock()
	if len(r.states) == 0 {
		return nil
	}
	return &FragmentError{StreamID: 0, Reason: ErrFragmentUnclosed}
}

// Reset discards all active fragment sequences.
func (r *Reassembler) Reset() {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.states = make(map[uint32]*fragmentState)
	r.used = 0
}

func cloneFrame(frame *Frame) *Frame {
	if frame == nil {
		return nil
	}
	cloned := *frame
	cloned.Metadata = cloneBytes(frame.Metadata)
	cloned.Data = cloneBytes(frame.Data)
	cloned.raw = nil
	if frame.Setup != nil {
		setup := *frame.Setup
		setup.ResumeToken = cloneBytes(frame.Setup.ResumeToken)
		setup.Metadata = cloneBytes(frame.Setup.Metadata)
		setup.Data = cloneBytes(frame.Setup.Data)
		cloned.Setup = &setup
	}
	if frame.Resume != nil {
		resume := *frame.Resume
		resume.ResumeToken = cloneBytes(frame.Resume.ResumeToken)
		cloned.Resume = &resume
	}
	return &cloned
}

// FragmentFrame splits a payload-bearing logical frame into RSocket fragment
// frames whose encoded RSocket-frame lengths are at most maxFrameSize. The
// first fragment retains the original frame type and type-specific fields;
// later fragments are PAYLOAD continuation frames. The returned sequence is
// accepted by Reassembler.Push and reconstructs an equivalent Frame.
func FragmentFrame(frame *Frame, maxFrameSize int) ([]*Frame, error) {
	if frame == nil {
		return nil, ErrInvalidFrameBody
	}
	if maxFrameSize < HeaderSize+1 {
		return nil, fmt.Errorf("%w: maxFrameSize=%d", ErrInvalidFragmentSize, maxFrameSize)
	}

	full, err := frame.AppendRaw(nil)
	if err != nil {
		return nil, err
	}
	if len(full) <= maxFrameSize {
		return []*Frame{frame}, nil
	}

	base := cloneFrame(frame)
	base.Data = nil
	base.Flags &^= FlagFollow
	baseRaw, err := base.AppendRaw(nil)
	if err != nil {
		return nil, err
	}
	firstDataBudget := maxFrameSize - len(baseRaw)
	if firstDataBudget < 0 {
		return nil, fmt.Errorf("%w: control frame needs %d bytes", ErrFrameTooLarge, len(baseRaw))
	}
	continuationBudget := maxFrameSize - HeaderSize

	data := frame.Data
	firstChunkLength := len(data)
	if firstChunkLength > firstDataBudget {
		firstChunkLength = firstDataBudget
	}

	fragments := make([]*Frame, 0, 2)
	first := cloneFrame(frame)
	first.Data = cloneBytes(data[:firstChunkLength])
	remaining := data[firstChunkLength:]
	if len(remaining) > 0 {
		first.Flags |= FlagFollow
	}
	fragments = append(fragments, first)

	for len(remaining) > 0 {
		chunkLength := len(remaining)
		if chunkLength > continuationBudget {
			chunkLength = continuationBudget
		}
		chunk := cloneBytes(remaining[:chunkLength])
		remaining = remaining[chunkLength:]
		continuation := &Frame{
			StreamID: frame.StreamID,
			Type:     TypePayload,
			Data:     chunk,
		}
		if len(remaining) > 0 {
			continuation.Flags = FlagFollow
		}
		fragments = append(fragments, continuation)
	}

	return fragments, nil
}
