package wal

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
)

const (
	frameMagic     = "TXWL"
	maxPayloadSize = 64 << 20
)

// Type identifies a WAL record.
type Type uint8

const (
	TypeBegin Type = iota + 1
	TypePut
	TypeDelete
	TypeCommit
	TypeRollback
	TypeCheckpoint
)

// Record is one write-ahead log entry. Mutation records carry both the new
// image and the previous image so recovery can undo interrupted transactions.
type Record struct {
	LSN       uint64
	Type      Type
	TxnID     string
	Key       string
	Value     []byte
	OldValue  []byte
	OldExists bool
}

var (
	// ErrCorrupt indicates a complete frame with an invalid checksum or payload.
	ErrCorrupt = errors.New("wal: corrupt record")
	// ErrTruncated indicates an incomplete trailing frame from a crash.
	ErrTruncated = errors.New("wal: truncated trailing frame")
)

func appendString(buf []byte, value string) []byte {
	buf = binary.BigEndian.AppendUint32(buf, uint32(len(value)))
	return append(buf, value...)
}

func appendBytes(buf, value []byte) []byte {
	buf = binary.BigEndian.AppendUint32(buf, uint32(len(value)))
	return append(buf, value...)
}

func encodePayload(record Record) []byte {
	payload := make([]byte, 0, 64+len(record.TxnID)+len(record.Key)+len(record.Value)+len(record.OldValue))
	payload = append(payload, byte(record.Type))
	payload = binary.BigEndian.AppendUint64(payload, record.LSN)
	payload = appendString(payload, record.TxnID)
	payload = appendString(payload, record.Key)
	payload = appendBytes(payload, record.Value)
	payload = appendBytes(payload, record.OldValue)
	if record.OldExists {
		payload = append(payload, 1)
	} else {
		payload = append(payload, 0)
	}
	return payload
}

func encodeFrame(record Record) []byte {
	payload := encodePayload(record)
	frame := make([]byte, 0, 12+len(payload))
	frame = append(frame, frameMagic...)
	frame = binary.BigEndian.AppendUint32(frame, uint32(len(payload)))
	frame = binary.BigEndian.AppendUint32(frame, crc32.ChecksumIEEE(payload))
	frame = append(frame, payload...)
	return frame
}

func readString(payload []byte, pos int) (string, int, error) {
	if pos+4 > len(payload) {
		return "", pos, ErrCorrupt
	}
	length := int(binary.BigEndian.Uint32(payload[pos : pos+4]))
	pos += 4
	if length < 0 || pos+length > len(payload) {
		return "", pos, ErrCorrupt
	}
	return string(payload[pos : pos+length]), pos + length, nil
}

func readBytes(payload []byte, pos int) ([]byte, int, error) {
	if pos+4 > len(payload) {
		return nil, pos, ErrCorrupt
	}
	length := int(binary.BigEndian.Uint32(payload[pos : pos+4]))
	pos += 4
	if length < 0 || pos+length > len(payload) {
		return nil, pos, ErrCorrupt
	}
	value := append([]byte(nil), payload[pos:pos+length]...)
	return value, pos + length, nil
}

func decodePayload(payload []byte) (Record, error) {
	if len(payload) < 9 {
		return Record{}, fmt.Errorf("%w: short payload", ErrCorrupt)
	}
	record := Record{
		Type: Type(payload[0]),
		LSN:  binary.BigEndian.Uint64(payload[1:9]),
	}
	pos := 9
	var err error
	if record.TxnID, pos, err = readString(payload, pos); err != nil {
		return Record{}, err
	}
	if record.Key, pos, err = readString(payload, pos); err != nil {
		return Record{}, err
	}
	if record.Value, pos, err = readBytes(payload, pos); err != nil {
		return Record{}, err
	}
	if record.OldValue, pos, err = readBytes(payload, pos); err != nil {
		return Record{}, err
	}
	if pos >= len(payload) {
		return Record{}, fmt.Errorf("%w: missing old-exists flag", ErrCorrupt)
	}
	record.OldExists = payload[pos] == 1
	pos++
	if pos != len(payload) {
		return Record{}, fmt.Errorf("%w: trailing payload bytes", ErrCorrupt)
	}
	return record, nil
}
