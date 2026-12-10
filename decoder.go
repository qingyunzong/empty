package wsframe

import (
	"encoding/binary"
	"fmt"
	"io"
	"math"
)

type Decoder struct {
	r   io.Reader
	cfg Config

	buf    []byte
	start  int
	end    int
	bufCap int

	frame   Frame
	utf8    utf8Validator
	inFrame bool
	msgType Opcode
}

// NewDecoder creates a streaming RFC 6455 frame decoder over r.
func NewDecoder(r io.Reader, cfg Config) (*Decoder, error) {
	normalized, err := cfg.normalized()
	if err != nil {
		return nil, err
	}
	return &Decoder{r: r, cfg: normalized}, nil
}

func (d *Decoder) fill(required int) error {
	if d.bufCap > 0 && len(d.buf) != d.bufCap {
		d.buf = d.buf[:d.bufCap]
	}
	if d.start > 0 {
		validLength := d.end - d.start
		copy(d.buf, d.buf[d.start:d.end])
		d.end = validLength
		d.start = 0
	}
	if d.end >= required {
		return nil
	}
	if d.bufCap < required {
		capacity := d.bufCap
		if capacity == 0 {
			capacity = 512
		}
		for capacity < required {
			capacity *= 2
		}
		grown := make([]byte, d.end, capacity)
		copy(grown, d.buf[:d.end])
		d.buf = grown
		d.bufCap = capacity
	}
	if len(d.buf) != d.bufCap {
		d.buf = d.buf[:d.bufCap]
	}

	for d.end < required {
		n, err := d.r.Read(d.buf[d.end:cap(d.buf)])
		if n < 0 {
			return errNegativeCount
		}
		d.end += n
		if err != nil {
			if err == io.EOF {
				if d.end == 0 {
					return io.EOF
				}
				return io.ErrUnexpectedEOF
			}
			return err
		}
		if n == 0 {
			return io.ErrNoProgress
		}
	}
	return nil
}

// ReadFrame reads exactly one complete frame or returns the first validation error.
// The returned payload references decoder memory and remains valid until the next
// ReadFrame call.
func (d *Decoder) ReadFrame() (*Frame, error) {
	if err := d.fill(2); err != nil {
		return nil, err
	}

	d.frame = Frame{}
	first := d.buf[d.start]
	second := d.buf[d.start+1]
	opcode := Opcode(first & 0x0f)
	masked := second&0x80 != 0
	length7 := int(second & 0x7f)

	headerLength := 2
	payloadLength := 0

	switch length7 {
	case 126:
		if err := d.fill(4); err != nil {
			return nil, err
		}
		headerLength = 4
		payloadLength = int(binary.BigEndian.Uint16(d.buf[d.start+2 : d.start+4]))
		if payloadLength <= 125 {
			return nil, fmt.Errorf("%w: 16-bit payload length is not minimal", ErrProtocol)
		}
		if payloadLength > d.cfg.MaxFramePayload {
			return nil, fmt.Errorf("%w: %d > %d", ErrFrameTooLarge, payloadLength, d.cfg.MaxFramePayload)
		}
	case 127:
		if err := d.fill(10); err != nil {
			return nil, err
		}
		headerLength = 10
		encoded := binary.BigEndian.Uint64(d.buf[d.start+2 : d.start+10])
		if encoded > math.MaxInt {
			return nil, fmt.Errorf("%w: payload length exceeds platform range", ErrFrameTooLarge)
		}
		payloadLength = int(encoded)
		if payloadLength <= 65535 {
			return nil, fmt.Errorf("%w: 64-bit payload length is not minimal", ErrProtocol)
		}
		if payloadLength > d.cfg.MaxFramePayload {
			return nil, fmt.Errorf("%w: %d > %d", ErrFrameTooLarge, payloadLength, d.cfg.MaxFramePayload)
		}
	default:
		payloadLength = length7
		if payloadLength > d.cfg.MaxFramePayload {
			return nil, fmt.Errorf("%w: %d > %d", ErrFrameTooLarge, payloadLength, d.cfg.MaxFramePayload)
		}
	}

	if first&0x70 != 0 {
		return nil, fmt.Errorf("%w: reserved RSV bits are set", ErrProtocol)
	}

	isControl := opcode >= 0x8
	if isControl {
		switch opcode {
		case Close, Ping, Pong:
		default:
			return nil, fmt.Errorf("%w: opcode %#x", ErrInvalidOpcode, byte(opcode))
		}
		if first&0x80 == 0 {
			return nil, fmt.Errorf("%w: control frame is fragmented", ErrProtocol)
		}
		if payloadLength > maxControlPayload {
			return nil, fmt.Errorf("%w: control payload exceeds 125 bytes", ErrProtocol)
		}
	}

	switch d.cfg.Direction {
	case ClientToServer:
		if !masked {
			return nil, ErrMaskRequired
		}
	case ServerToClient:
		if masked {
			return nil, ErrUnexpectedMask
		}
	}

	if !isControl {
		switch opcode {
		case Continuation:
			if !d.inFrame {
				return nil, fmt.Errorf("%w: continuation frame without a start frame", ErrProtocol)
			}
		case Text, Binary:
			if d.inFrame {
				return nil, fmt.Errorf("%w: data frame starts before previous message ends", ErrProtocol)
			}
		default:
			return nil, fmt.Errorf("%w: opcode %#x", ErrInvalidOpcode, byte(opcode))
		}
	}

	if masked {
		headerLength += 4
	}
	payloadStart := d.start + headerLength
	totalLength := headerLength + payloadLength
	if err := d.fill(totalLength); err != nil {
		return nil, err
	}

	payload := d.buf[payloadStart : payloadStart+payloadLength]
	if masked {
		key := d.buf[payloadStart-4 : payloadStart]
		for i := range payload {
			payload[i] ^= key[i&3]
		}
		d.frame.MaskingKey = [4]byte{key[0], key[1], key[2], key[3]}
	}

	if isControl && opcode == Close {
		if err := validateClosePayload(payload); err != nil {
			return nil, err
		}
	}

	fin := first&0x80 != 0
	if !isControl {
		switch opcode {
		case Text:
			d.utf8.reset()
			if err := d.utf8.write(payload); err != nil {
				return nil, err
			}
			if fin {
				if err := d.utf8.end(); err != nil {
					return nil, err
				}
				d.utf8.reset()
			}
		case Continuation:
			if d.msgType == Text {
				if err := d.utf8.write(payload); err != nil {
					return nil, err
				}
				if fin {
					if err := d.utf8.end(); err != nil {
						return nil, err
					}
					d.utf8.reset()
				}
			}
		}

		if opcode == Text || opcode == Binary {
			d.msgType = opcode
		}
		if fin {
			d.inFrame = false
			d.msgType = 0
		} else {
			d.inFrame = true
		}
	}

	d.frame.Fin = fin
	d.frame.Opcode = opcode
	d.frame.Masked = masked
	d.frame.Payload = payload
	d.start += totalLength
	return &d.frame, nil
}
