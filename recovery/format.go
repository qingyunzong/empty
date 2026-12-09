package recovery

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"hash/crc64"
)

const (
	Magic       = "PWAL"
	Version     = uint16(1)
	HeaderSize  = 40
	entrySize   = 12
	MaxPayload  = 256 << 20
	magicLength = 4
)

type FrameType uint8

const (
	FrameData     FrameType = 1
	FrameBoundary FrameType = 2
)

const FlagRepaired uint8 = 1

var (
	ErrCorruptFrame        = errors.New("recovery: corrupt WAL frame")
	ErrChecksumMismatch    = errors.New("recovery: checksum boundary mismatch")
	ErrUnsafeTail          = errors.New("recovery: unsafe damaged tail")
	ErrInvalidRepairConfig = errors.New("recovery: invalid repair configuration")
)

type CheckEntry struct {
	Seq      uint32
	Checksum uint64
}

type header struct {
	Type     FrameType
	Flags    uint8
	BatchID  uint64
	Seq      uint32
	Count    uint32
	Length   uint32
	Checksum uint64
}

var crc64ISO = crc64.MakeTable(crc64.ISO)

func DefaultChecksum(payload []byte) uint64 {
	return crc64.Checksum(payload, crc64ISO)
}

func EncodeEntries(entries []CheckEntry) ([]byte, uint64) {
	payload := make([]byte, len(entries)*entrySize)
	for index, entry := range entries {
		offset := index * entrySize
		binary.LittleEndian.PutUint32(payload[offset:offset+4], entry.Seq)
		binary.LittleEndian.PutUint64(payload[offset+4:offset+entrySize], entry.Checksum)
	}
	return payload, AggregateChecksum(entries)
}

func DecodeEntries(payload []byte) ([]CheckEntry, uint64, error) {
	if len(payload)%entrySize != 0 {
		return nil, 0, fmt.Errorf("%w: boundary payload length %d", ErrCorruptFrame, len(payload))
	}

	count := len(payload) / entrySize
	entries := make([]CheckEntry, count)
	for index := range entries {
		offset := index * entrySize
		entries[index] = CheckEntry{
			Seq:      binary.LittleEndian.Uint32(payload[offset : offset+4]),
			Checksum: binary.LittleEndian.Uint64(payload[offset+4 : offset+entrySize]),
		}
	}
	return entries, AggregateChecksum(entries), nil
}

func AggregateChecksum(entries []CheckEntry) uint64 {
	hash := crc64.New(crc64ISO)
	var encoded [entrySize]byte
	for _, entry := range entries {
		binary.LittleEndian.PutUint32(encoded[:4], entry.Seq)
		binary.LittleEndian.PutUint64(encoded[4:], entry.Checksum)
		_, _ = hash.Write(encoded[:])
	}
	return hash.Sum64()
}

func writeHeader(buffer []byte, frameType FrameType, flags uint8, batchID uint64, seq uint32, count uint32, length uint32, checksum uint64) {
	copy(buffer[0:magicLength], Magic)
	binary.LittleEndian.PutUint16(buffer[4:6], Version)
	buffer[6] = byte(frameType)
	buffer[7] = flags
	binary.LittleEndian.PutUint64(buffer[8:16], batchID)
	binary.LittleEndian.PutUint32(buffer[16:20], seq)
	binary.LittleEndian.PutUint32(buffer[20:24], count)
	binary.LittleEndian.PutUint32(buffer[24:28], length)
	binary.LittleEndian.PutUint64(buffer[28:36], checksum)
	binary.LittleEndian.PutUint32(buffer[36:HeaderSize], crc32.ChecksumIEEE(buffer[:36]))
}

func decodeHeader(buffer []byte) (header, error) {
	if len(buffer) != HeaderSize {
		return header{}, fmt.Errorf("%w: short header", ErrCorruptFrame)
	}
	if string(buffer[0:magicLength]) != Magic {
		return header{}, fmt.Errorf("%w: bad magic", ErrCorruptFrame)
	}
	if binary.LittleEndian.Uint16(buffer[4:6]) != Version {
		return header{}, fmt.Errorf("%w: unsupported version", ErrCorruptFrame)
	}
	expectedCRC := binary.LittleEndian.Uint32(buffer[36:HeaderSize])
	actualCRC := crc32.ChecksumIEEE(buffer[:36])
	if expectedCRC != actualCRC {
		return header{}, fmt.Errorf("%w: header CRC mismatch", ErrCorruptFrame)
	}

	return header{
		Type:     FrameType(buffer[6]),
		Flags:    buffer[7],
		BatchID:  binary.LittleEndian.Uint64(buffer[8:16]),
		Seq:      binary.LittleEndian.Uint32(buffer[16:20]),
		Count:    binary.LittleEndian.Uint32(buffer[20:24]),
		Length:   binary.LittleEndian.Uint32(buffer[24:28]),
		Checksum: binary.LittleEndian.Uint64(buffer[28:36]),
	}, nil
}
