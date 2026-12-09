package nsqcodec

import (
	"encoding/binary"
	"fmt"
	"io"
	"math"
	"strconv"
)

// AppendMagic appends the four-byte "  V2" magic to dst.
func AppendMagic(dst []byte) []byte { return append(dst, Magic...) }

// WriteMagic writes the protocol magic to w.
func WriteMagic(w io.Writer) error {
	_, err := io.WriteString(w, Magic)
	return err
}

// AppendLine appends a space-separated text command line terminated by LF.
func AppendLine(dst []byte, tokens ...string) []byte {
	for i, token := range tokens {
		if i > 0 {
			dst = append(dst, ' ')
		}
		dst = append(dst, token...)
	}
	return append(dst, '\n')
}

// AppendLengthPrefix appends a big-endian uint32 length prefix.
func AppendLengthPrefix(dst []byte, length int) []byte {
	var header [4]byte
	binary.BigEndian.PutUint32(header[:], uint32(length))
	return append(dst, header[:]...)
}

// AppendLengthBody appends [u32 big-endian length][body].
func AppendLengthBody(dst, body []byte) []byte {
	dst = AppendLengthPrefix(dst, len(body))
	return append(dst, body...)
}

// EncodeCommand encodes a line-only command such as RDY/FIN/NOP:
//
//	EncodeCommand("RDY", "100") -> "RDY 100\n"
func EncodeCommand(tokens ...string) []byte {
	return AppendLine(nil, tokens...)
}

// EncodeBodyCommand encodes "name arg...\n" followed by a length-prefixed
// body (IDENTIFY/PUB/MPUB style).
func EncodeBodyCommand(name string, args []string, body []byte) []byte {
	tokens := make([]string, 0, len(args)+1)
	tokens = append(tokens, name)
	tokens = append(tokens, args...)
	dst := AppendLine(nil, tokens...)
	return AppendLengthBody(dst, body)
}

// EncodeIdentify encodes an IDENTIFY command with its JSON body.
func EncodeIdentify(jsonBody []byte) []byte {
	return EncodeBodyCommand(CmdIdentify, nil, jsonBody)
}

// EncodePUB encodes a PUB command with the raw message body.
func EncodePUB(topic string, body []byte) []byte {
	return EncodeBodyCommand(CmdPUB, []string{topic}, body)
}

// EncodeRDY encodes an RDY command.
func EncodeRDY(count int64) []byte {
	return EncodeCommand(CmdRDY, strconv.FormatInt(count, 10))
}

// EncodeFIN encodes a FIN command for a 16-byte MessageID.
func EncodeFIN(id MessageID) []byte {
	return EncodeCommand(CmdFIN, id.String())
}

// EncodeFINToken encodes a FIN command from a raw 16-byte ID token string.
func EncodeFINToken(token string) []byte {
	return EncodeCommand(CmdFIN, token)
}

// EncodeREQ encodes a REQ command with a 16-byte MessageID and timeout.
func EncodeREQ(id MessageID, timeoutMS int64) []byte {
	return EncodeCommand(CmdREQ, id.String(), strconv.FormatInt(timeoutMS, 10))
}

// BuildMPUBBody builds the nested MPUB body
// ([u32 count][u32 len][msg]...) with the same bounds enforced by the
// decoder: the total body must not exceed DefaultMaxFrameSize and counts
// must fit uint32.
func BuildMPUBBody(messages [][]byte) ([]byte, error) {
	if uint64(len(messages)) > math.MaxUint32 {
		return nil, fmt.Errorf("%w: %d messages exceeds uint32 count", ErrMPUBCount, len(messages))
	}
	var total uint64 = 4
	for _, message := range messages {
		if uint64(len(message)) > math.MaxUint32 {
			return nil, fmt.Errorf("%w: sub-message of %d bytes exceeds uint32", ErrFrameTooLarge, len(message))
		}
		total += 4 + uint64(len(message))
	}
	if total > DefaultMaxFrameSize {
		return nil, fmt.Errorf("%w: MPUB body size %d exceeds %d", ErrFrameTooLarge, total, DefaultMaxFrameSize)
	}
	body := make([]byte, 0, int(total))
	var header [4]byte
	binary.BigEndian.PutUint32(header[:], uint32(len(messages)))
	body = append(body, header[:]...)
	for _, message := range messages {
		binary.BigEndian.PutUint32(header[:], uint32(len(message)))
		body = append(body, header[:]...)
		body = append(body, message...)
	}
	return body, nil
}

// EncodeMPUB encodes an MPUB command for topic with the given messages.
func EncodeMPUB(topic string, messages [][]byte) ([]byte, error) {
	body, err := BuildMPUBBody(messages)
	if err != nil {
		return nil, err
	}
	return EncodeBodyCommand(CmdMPUB, []string{topic}, body), nil
}

// AppendFrame appends a server frame: [u32 size][u32 type][data], where
// size = 4 + len(data) (the type field is included in the size).
func AppendFrame(dst []byte, frameType FrameType, data []byte) []byte {
	var header [4]byte
	binary.BigEndian.PutUint32(header[:], uint32(len(data)+4))
	dst = append(dst, header[:]...)
	binary.BigEndian.PutUint32(header[:], uint32(frameType))
	dst = append(dst, header[:]...)
	dst = append(dst, data...)
	return dst
}

// EncodeFrame encodes a server frame.
func EncodeFrame(frameType FrameType, data []byte) []byte {
	return AppendFrame(nil, frameType, data)
}

// EncodeResponse encodes a FrameResponse with a text payload (e.g. "OK").
func EncodeResponse(text string) []byte {
	return EncodeFrame(FrameResponse, []byte(text))
}

// EncodeError encodes a FrameError with an "E_*" payload.
func EncodeError(text string) []byte {
	return EncodeFrame(FrameError, []byte(text))
}

// EncodeMessageFrame encodes a FrameMessage carrying one NSQ message.
func EncodeMessageFrame(timestampNS int64, attempts uint16, id MessageID, body []byte) []byte {
	data := make([]byte, messageFixedHeader+len(body))
	binary.BigEndian.PutUint64(data[0:8], uint64(timestampNS))
	binary.BigEndian.PutUint16(data[8:10], attempts)
	copy(data[10:10+MsgIDSize], id[:])
	binary.BigEndian.PutUint32(data[10+MsgIDSize:messageFixedHeader], uint32(len(body)))
	copy(data[messageFixedHeader:], body)
	return EncodeFrame(FrameMessage, data)
}

// WriteFrame writes a server frame to w.
func WriteFrame(w io.Writer, frameType FrameType, data []byte) error {
	frame := EncodeFrame(frameType, data)
	_, err := w.Write(frame)
	return err
}
