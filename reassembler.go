package wsframe

import (
	"fmt"
	"io"
)

type Reassembler struct {
	decoder *Decoder

	inFrame bool
	msgType Opcode
	buf     []byte

	event   Event
	frame   Frame
	message Message
}

// NewReassembler creates a decoder that groups fragmented data frames while
// returning interleaved control frames immediately.
func NewReassembler(r io.Reader, cfg Config) (*Reassembler, error) {
	decoder, err := NewDecoder(r, cfg)
	if err != nil {
		return nil, err
	}
	return &Reassembler{decoder: decoder}, nil
}

// ReadEvent returns either an interleaved control frame or a complete message.
// The returned event references reassembler memory until the next ReadEvent call.
func (a *Reassembler) ReadEvent() (*Event, error) {
	for {
		frame, err := a.decoder.ReadFrame()
		if err != nil {
			return nil, err
		}

		a.event = Event{}
		if frame.Opcode >= 0x8 {
			a.frame = *frame
			a.event.Kind = ControlEvent
			a.event.Frame = &a.frame
			return &a.event, nil
		}

		if frame.Opcode == Text || frame.Opcode == Binary {
			a.msgType = frame.Opcode
			a.inFrame = true
			a.buf = a.buf[:0]
		} else if !a.inFrame {
			return nil, fmt.Errorf("%w: reassembler lost message start state", ErrProtocol)
		}

		total := len(a.buf) + len(frame.Payload)
		if total > a.decoder.cfg.MaxMessagePayload {
			return nil, fmt.Errorf("%w: %d > %d", ErrMessageTooLarge, total, a.decoder.cfg.MaxMessagePayload)
		}
		a.buf = append(a.buf, frame.Payload...)

		if !frame.Fin {
			continue
		}

		a.message = Message{Type: a.msgType, Payload: a.buf}
		a.inFrame = false
		a.msgType = 0
		a.buf = nil
		a.event.Kind = MessageEvent
		a.event.Message = &a.message
		return &a.event, nil
	}
}
