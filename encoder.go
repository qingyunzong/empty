package wsframe

import (
	"crypto/rand"
	"encoding/binary"
	"fmt"
	"io"
	"sync"
)

type Encoder struct {
	w           io.Writer
	cfg         Config
	mu          sync.Mutex
	inFrame     bool
	msgType     Opcode
	utf8        utf8Validator
	messageSize int
}

// NewEncoder creates a direction-aware frame encoder over w.
func NewEncoder(w io.Writer, cfg Config) (*Encoder, error) {
	normalized, err := cfg.normalized()
	if err != nil {
		return nil, err
	}
	return &Encoder{w: w, cfg: normalized}, nil
}

// WriteMessage writes one complete text or binary message as a single frame.
func (e *Encoder) WriteMessage(opcode Opcode, payload []byte) error {
	if opcode != Text && opcode != Binary {
		return fmt.Errorf("%w: WriteMessage requires text or binary opcode", ErrInvalidOpcode)
	}
	if len(payload) > e.cfg.MaxMessagePayload || len(payload) > e.cfg.MaxFramePayload {
		return fmt.Errorf("%w: %d", ErrFrameTooLarge, len(payload))
	}
	if opcode == Text && !validUTF8(payload) {
		return ErrUTF8
	}
	return e.WriteFrame(&Frame{Fin: true, Opcode: opcode, Payload: payload})
}

// WriteControl writes one complete close, ping, or pong frame.
func (e *Encoder) WriteControl(opcode Opcode, payload []byte) error {
	if opcode != Close && opcode != Ping && opcode != Pong {
		return fmt.Errorf("%w: WriteControl requires close, ping, or pong opcode", ErrInvalidOpcode)
	}
	return e.WriteFrame(&Frame{Fin: true, Opcode: opcode, Payload: payload})
}

// WriteFrame validates and writes a frame, including stateful fragmented data messages.
func (e *Encoder) WriteFrame(frame *Frame) error {
	if frame == nil {
		return fmt.Errorf("wsframe: frame must not be nil")
	}
	e.mu.Lock()
	defer e.mu.Unlock()

	if frame.RSV1 || frame.RSV2 || frame.RSV3 {
		return fmt.Errorf("%w: reserved RSV bits are set", ErrProtocol)
	}

	isControl := frame.Opcode >= 0x8
	if isControl {
		switch frame.Opcode {
		case Close, Ping, Pong:
		default:
			return fmt.Errorf("%w: opcode %#x", ErrInvalidOpcode, byte(frame.Opcode))
		}
		if !frame.Fin {
			return fmt.Errorf("%w: control frame must not be fragmented", ErrProtocol)
		}
		if len(frame.Payload) > maxControlPayload {
			return fmt.Errorf("%w: control payload exceeds 125 bytes", ErrProtocol)
		}
		if frame.Opcode == Close {
			if err := validateClosePayload(frame.Payload); err != nil {
				return err
			}
		}
	} else {
		switch frame.Opcode {
		case Continuation:
			if !e.inFrame {
				return fmt.Errorf("%w: continuation frame without a start frame", ErrProtocol)
			}
		case Text, Binary:
			if e.inFrame {
				return fmt.Errorf("%w: data frame starts before previous message ends", ErrProtocol)
			}
		default:
			return fmt.Errorf("%w: opcode %#x", ErrInvalidOpcode, byte(frame.Opcode))
		}

		if len(frame.Payload) > e.cfg.MaxFramePayload {
			return fmt.Errorf("%w: %d > %d", ErrFrameTooLarge, len(frame.Payload), e.cfg.MaxFramePayload)
		}
		if e.inFrame && e.messageSize+len(frame.Payload) > e.cfg.MaxMessagePayload {
			return fmt.Errorf("%w: %d > %d", ErrMessageTooLarge, e.messageSize+len(frame.Payload), e.cfg.MaxMessagePayload)
		}

		if frame.Opcode == Text {
			e.utf8.reset()
			if !validUTF8Prefix(frame.Payload, frame.Fin) {
				e.resetMessageState()
				return ErrUTF8
			}
		} else if frame.Opcode == Continuation && e.msgType == Text {
			if !validUTF8Continuation(&e.utf8, frame.Payload, frame.Fin) {
				e.resetMessageState()
				return ErrUTF8
			}
		}
	}

	header := make([]byte, 0, maxHeaderLength)
	b0 := byte(frame.Opcode)
	if frame.Fin {
		b0 |= 0x80
	}
	header = append(header, b0)

	masked := e.cfg.Direction == ClientToServer
	maskBit := byte(0)
	if masked {
		maskBit = 0x80
	}
	payloadLength := len(frame.Payload)
	switch {
	case payloadLength <= 125:
		header = append(header, maskBit|byte(payloadLength))
	case payloadLength <= mathMaxUint16:
		header = append(header, maskBit|126)
		header = binary.BigEndian.AppendUint16(header, uint16(payloadLength))
	default:
		header = append(header, maskBit|127)
		header = binary.BigEndian.AppendUint64(header, uint64(payloadLength))
	}

	var key [4]byte
	if masked {
		if _, err := rand.Read(key[:]); err != nil {
			return err
		}
		header = append(header, key[:]...)
	}

	if err := e.writeAll(header); err != nil {
		e.resetMessageState()
		return err
	}
	if masked {
		if err := e.writeMaskedPayload(frame.Payload, key); err != nil {
			e.resetMessageState()
			return err
		}
	} else {
		if err := e.writeAll(frame.Payload); err != nil {
			e.resetMessageState()
			return err
		}
	}

	if !isControl {
		if frame.Opcode == Text || frame.Opcode == Binary {
			e.msgType = frame.Opcode
		}
		e.messageSize += len(frame.Payload)
		if frame.Fin {
			e.resetMessageState()
		} else {
			e.inFrame = true
		}
	}
	return nil
}

func (e *Encoder) resetMessageState() {
	e.inFrame = false
	e.msgType = 0
	e.messageSize = 0
	e.utf8.reset()
}

func validUTF8Prefix(payload []byte, complete bool) bool {
	var validator utf8Validator
	if err := validator.write(payload); err != nil {
		return false
	}
	if complete {
		return validator.end() == nil
	}
	return true
}

func validUTF8Continuation(validator *utf8Validator, payload []byte, complete bool) bool {
	if err := validator.write(payload); err != nil {
		return false
	}
	if complete {
		return validator.end() == nil
	}
	return true
}

const mathMaxUint16 = 65535

func (e *Encoder) writeAll(p []byte) error {
	for len(p) > 0 {
		n, err := e.w.Write(p)
		if n < 0 {
			return errNegativeCount
		}
		if n == 0 {
			if err == nil {
				return io.ErrNoProgress
			}
			return err
		}
		p = p[n:]
		if err != nil {
			return err
		}
	}
	return nil
}

func (e *Encoder) writeMaskedPayload(payload []byte, key [4]byte) error {
	var block [512]byte
	for len(payload) > 0 {
		n := len(payload)
		if n > len(block) {
			n = len(block)
		}
		for i := 0; i < n; i++ {
			block[i] = payload[i] ^ key[i&3]
		}
		if err := e.writeAll(block[:n]); err != nil {
			return err
		}
		payload = payload[n:]
	}
	return nil
}
