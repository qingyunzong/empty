package ccsds

import (
	"fmt"
)

// Message is a reassembled logical Space Packet data field. For an
// unsegmented input packet it is a zero-copy view of that packet's data.
// For a segmented transfer Data is a newly allocated contiguous buffer.
type Message struct {
	// APID is the Application Process Identifier shared by all segments.
	APID uint16

	// Header is the first segment header with SequenceFlags normalized to
	// FlagsUnsegmented. Its SequenceCount remains the first segment count.
	Header Header

	// SegmentCount is one for an unsegmented packet and the number of wire
	// segments concatenated for a segmented message.
	SegmentCount int

	// Data is the concatenated Packet Data Field.
	Data []byte
}

type apidTransfer struct {
	data         []byte
	firstHeader  Header
	segmentCount int
}

// Reassembler performs strict CCSDS sequence-flag state transitions and
// per-APID sequence tracking. Multiple APIDs may have open transfers at
// the same time; their state is kept in separate map entries.
//
// A Reassembler is not safe for concurrent Push calls on the same instance.
// Use one Reassembler per stream/goroutine.
type Reassembler struct {
	cfg          Config
	transfers    map[uint16]*apidTransfer
	lastSequence map[uint16]uint16 // stored as count+1; zero means unseen
	pendingBytes int
}

// NewReassembler creates a strict bounded reassembler with DefaultConfig.
func NewReassembler() *Reassembler {
	return newReassembler(DefaultConfig())
}

// NewReassemblerWithConfig creates a reassembler with validated options.
func NewReassemblerWithConfig(cfg Config) (*Reassembler, error) {
	normalized, err := cfg.normalized()
	if err != nil {
		return nil, err
	}
	return newReassembler(normalized), nil
}

func newReassembler(cfg Config) *Reassembler {
	return &Reassembler{
		cfg:          cfg,
		transfers:    make(map[uint16]*apidTransfer),
		lastSequence: make(map[uint16]uint16),
	}
}

// Config returns the normalized configuration.
func (r *Reassembler) Config() Config {
	return r.cfg
}

// Push accepts one decoded wire packet. It returns nil Message and nil error
// while a segmented transfer is incomplete. When the final segment arrives it
// returns the reassembled Message. Invalid records return an error and any
// partial transfer for that APID is discarded.
func (r *Reassembler) Push(packet *Packet) (*Message, error) {
	if packet == nil {
		return nil, ErrNilPacket
	}
	if err := packet.Validate(r.cfg); err != nil {
		return nil, err
	}

	header := packet.Header
	if err := r.trackSequence(header); err != nil {
		r.abortTransfer(header.APID)
		return nil, err
	}

	switch header.Flags {
	case FlagsUnsegmented:
		if existing := r.transfers[header.APID]; existing != nil {
			r.abortTransfer(header.APID)
			return nil, protocolError("sequence-state", ErrInvalidSequenceTransition, header,
				fmt.Sprintf("unsegmented packet arrived while %d-segment transfer was open",
					existing.segmentCount))
		}
		return &Message{
			APID:         header.APID,
			Header:       header,
			SegmentCount: 1,
			Data:         packet.Data,
		}, nil

	case FlagsFirst:
		if existing := r.transfers[header.APID]; existing != nil {
			r.abortTransfer(header.APID)
			return nil, protocolError("sequence-state", ErrInvalidSequenceTransition, header,
				fmt.Sprintf("first segment arrived while %d-segment transfer was open",
					existing.segmentCount))
		}
		if reason := r.checkFirstLimits(header, packet.Data); reason != "" {
			return nil, protocolError("reassembly-limit", ErrReassemblyLimit, header, reason)
		}
		data := appendBytes(nil, packet.Data)
		r.transfers[header.APID] = &apidTransfer{
			data:         data,
			firstHeader:  header,
			segmentCount: 1,
		}
		r.pendingBytes += len(data)
		return nil, nil

	case FlagsContinuation, FlagsLast:
		transfer := r.transfers[header.APID]
		if transfer == nil {
			return nil, protocolError("sequence-state", ErrInvalidSequenceTransition, header,
				"continuation/last segment arrived without a first segment")
		}
		if !sameSegmentIdentity(transfer.firstHeader, header) {
			r.abortTransfer(header.APID)
			return nil, protocolError("segment-header-mismatch", ErrInconsistentSegmentHeader, header,
				"version, packet type, secondary-header flag or APID changed inside one transfer")
		}
		newLength := len(transfer.data) + len(packet.Data)
		if newLength > r.cfg.MaxMessageSize || r.pendingBytes+len(packet.Data) > r.cfg.MaxPendingBytes {
			r.abortTransfer(header.APID)
			return nil, protocolError("reassembly-limit", ErrReassemblyLimit, header,
				fmt.Sprintf("assembled size %d would exceed message limit %d or pending budget %d",
					newLength, r.cfg.MaxMessageSize, r.cfg.MaxPendingBytes))
		}

		combined := appendBytes(transfer.data, packet.Data)
		transfer.data = combined
		transfer.segmentCount++
		r.pendingBytes += len(packet.Data)

		if header.Flags == FlagsContinuation {
			return nil, nil
		}

		firstHeader := transfer.firstHeader
		firstHeader.Flags = FlagsUnsegmented
		message := &Message{
			APID:         header.APID,
			Header:       firstHeader,
			SegmentCount: transfer.segmentCount,
			Data:         transfer.data,
		}
		r.pendingBytes -= len(transfer.data)
		delete(r.transfers, header.APID)
		return message, nil

	default:
		return nil, protocolError("sequence-state", ErrInvalidSequenceTransition, header,
			fmt.Sprintf("unknown sequence flags %d", uint8(header.Flags)))
	}
}

// Feed is an alias for Push.
func (r *Reassembler) Feed(packet *Packet) (*Message, error) {
	return r.Push(packet)
}

// ResetAPID discards any open transfer and sequence history for one APID.
func (r *Reassembler) ResetAPID(apid uint16) {
	r.abortTransfer(apid)
	delete(r.lastSequence, apid)
}

// Reset discards all open transfers and sequence history.
func (r *Reassembler) Reset() {
	r.transfers = make(map[uint16]*apidTransfer)
	r.lastSequence = make(map[uint16]uint16)
	r.pendingBytes = 0
}

// PendingBytes returns copied payload bytes currently retained by open transfers.
func (r *Reassembler) PendingBytes() int {
	return r.pendingBytes
}

// ActiveAPIDs returns the number of APIDs with an incomplete transfer.
func (r *Reassembler) ActiveAPIDs() int {
	return len(r.transfers)
}

func (r *Reassembler) trackSequence(header Header) error {
	encoded, known := r.lastSequence[header.APID]
	if !known || encoded == 0 {
		r.lastSequence[header.APID] = header.SequenceCount + 1
		return nil
	}

	lastCount := encoded - 1
	distance := (int(header.SequenceCount) - int(lastCount) + SequenceCountModulus) % SequenceCountModulus
	if distance == 0 {
		if !r.cfg.DisableDuplicateDetection {
			return protocolError("duplicate-sequence", ErrDuplicateSequence, header,
				fmt.Sprintf("count %d repeated for APID %d", header.SequenceCount, header.APID))
		}
		return nil
	}

	missing := distance - 1
	r.lastSequence[header.APID] = header.SequenceCount + 1
	if missing > 0 && !r.cfg.DisableSequenceGapCheck {
		return protocolError("sequence-gap", ErrSequenceGap, header,
			fmt.Sprintf("previous count %d, current %d; %d count(s) missing",
				lastCount, header.SequenceCount, missing))
	}
	return nil
}

func (r *Reassembler) checkFirstLimits(header Header, data []byte) string {
	if len(data) > r.cfg.MaxMessageSize {
		return fmt.Sprintf("first segment size %d exceeds MaxMessageSize %d",
			len(data), r.cfg.MaxMessageSize)
	}
	if r.pendingBytes+len(data) > r.cfg.MaxPendingBytes {
		return fmt.Sprintf("first segment size %d would exceed MaxPendingBytes %d (currently %d)",
			len(data), r.cfg.MaxPendingBytes, r.pendingBytes)
	}
	if _, exists := r.transfers[header.APID]; !exists && len(r.transfers) >= r.cfg.MaxActiveAPIDs {
		return fmt.Sprintf("active APID limit %d reached", r.cfg.MaxActiveAPIDs)
	}
	return ""
}

func (r *Reassembler) abortTransfer(apid uint16) {
	if transfer := r.transfers[apid]; transfer != nil {
		r.pendingBytes -= len(transfer.data)
		delete(r.transfers, apid)
	}
}

func sameSegmentIdentity(first, current Header) bool {
	return first.Version == current.Version &&
		first.PacketType == current.PacketType &&
		first.SecondaryHeader == current.SecondaryHeader &&
		first.APID == current.APID
}

func appendBytes(destination, segment []byte) []byte {
	combined := make([]byte, len(destination)+len(segment))
	copy(combined, destination)
	copy(combined[len(destination):], segment)
	return combined
}
