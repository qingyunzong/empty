package frame

import (
	"context"
	"errors"
	"io"
)

// EventKind classifies a Session event.
type EventKind int

const (
	// EventControl is a HEL/ACK/ERR connection-protocol frame (Event.Frame).
	EventControl EventKind = iota
	// EventOpenChannel is an OPN frame (Event.Frame).
	EventOpenChannel
	// EventCloseChannel is a CLO frame (Event.Frame).
	EventCloseChannel
	// EventMessage is a fully reassembled MSG Message (Event.Message).
	EventMessage
	// EventAbort is a MSG 'A' abort (Event.Abort, Event.Frame).
	EventAbort
)

// Event is one decoded and state-processed stream event.
type Event struct {
	Kind    EventKind
	Frame   Frame
	Message *Message
	Abort   *AbortError
}

// Session ties a streaming Reader and an Assembler into the proxy read loop.
// It performs frame validation, per-direction sequence ordering and chunk
// reassembly, then delivers events to the handler. Protocol/sequence errors
// are returned from Run so the proxy can tear down the channel instead of
// blocking on missing chunks.
type Session struct {
	Reader    *Reader
	Assembler *Assembler
}

// NewSession builds a Session over r with the given limits and optional pinned
// SecureChannelId (0 accepts any).
func NewSession(r io.Reader, limits Limits, channelID uint32) *Session {
	return &Session{
		Reader:    NewReader(r, limits),
		Assembler: NewAssembler(limits, channelID),
	}
}

// Run reads frames until clean EOF, ctx cancellation, a handler error or a
// protocol violation. The handler may return a sentinel/error to stop the
// loop. An abort chunk is delivered as EventAbort and the loop continues (the
// specification requires discarding the aborted Message without closing the
// SecureChannel); the proxy decides whether to close.
func (s *Session) Run(ctx context.Context, handle func(Event) error) error {
	for {
		if ctx != nil {
			select {
			case <-ctx.Done():
				return ctx.Err()
			default:
			}
		}

		f, err := s.Reader.Next()
		if errors.Is(err, io.EOF) {
			return nil
		}
		if err != nil {
			return err
		}

		switch f.MessageType {
		case TypeHello, TypeAcknowledge, TypeError:
			if handle != nil {
				if err := handle(Event{Kind: EventControl, Frame: f}); err != nil {
					return err
				}
			}

		case TypeOpenSecureChannel, TypeCloseSecureChannel:
			if _, err := s.Assembler.Feed(f); err != nil {
				return err
			}
			kind := EventOpenChannel
			if f.MessageType == TypeCloseSecureChannel {
				kind = EventCloseChannel
			}
			if handle != nil {
				if err := handle(Event{Kind: kind, Frame: f}); err != nil {
					return err
				}
			}

		case TypeMessage:
			msg, err := s.Assembler.Feed(f)
			if err != nil {
				var abort *AbortError
				if errors.As(err, &abort) {
					if handle != nil {
						if herr := handle(Event{Kind: EventAbort, Frame: f, Abort: abort}); herr != nil {
							return herr
						}
					}
					continue
				}
				return err
			}
			if msg != nil && handle != nil {
				if err := handle(Event{Kind: EventMessage, Frame: f, Message: msg}); err != nil {
					return err
				}
			}
		}
	}
}

// RunCollect drains the session and returns all events. It is a test/helper
// convenience; production proxies should pass a streaming handler.
func (s *Session) RunCollect(ctx context.Context) ([]Event, error) {
	var events []Event
	err := s.Run(ctx, func(ev Event) error {
		events = append(events, ev)
		return nil
	})
	return events, err
}
