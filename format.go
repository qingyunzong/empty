package wal

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
)

const (
	frameMagic   uint32 = 0x4c415752 // "RWAL" in little-endian byte order
	frameVersion byte   = 1
	headerSize          = 32
	crcSize             = 4

	flagCycleStart byte = 1 << iota

	sbMagic0 = 'R'
	sbMagic1 = 'W'
	sbMagic2 = 'A'
	sbMagic3 = 'L'
	sbMagic4 = 'S'
	sbMagic5 = 'B'
	sbMagic6 = '0'
	sbMagic7 = '1'

	superblockVersion uint32 = 1
	superblockSize           = 64
	metaSlotSize      int64  = 512
	metaSlotCount            = 2
	dataOffset        int64  = metaSlotSize * metaSlotCount

	defaultCapacity   int64 = 1 << 20
	minCapacity       int64 = 64
	defaultMaxPayload       = 1 << 20
	maxAllowedPayload       = 1 << 24
)

var (
	// ErrClosed is returned when an Append or Sync is called after Close.
	ErrClosed = errors.New("wal: writer is closed")
	// ErrPathRequired is returned when Config.Path is empty.
	ErrPathRequired = errors.New("wal: Config.Path is required")
	// ErrCapacityTooSmall is returned when the ring cannot hold even one frame.
	ErrCapacityTooSmall = errors.New("wal: ring capacity is too small")
	// ErrRecordTooLarge is returned when one framed record cannot fit in the ring.
	ErrRecordTooLarge = errors.New("wal: record is larger than ring capacity")
	// ErrPayloadTooLarge is returned when Config.MaxPayload rejects a payload.
	ErrPayloadTooLarge = errors.New("wal: payload exceeds Config.MaxPayload")

	errBadMagic        = errors.New("wal: invalid frame magic")
	errBadVersion      = errors.New("wal: unsupported frame version")
	errBadHeaderSize   = errors.New("wal: invalid frame header size")
	errBadHeaderCRC    = errors.New("wal: frame header CRC mismatch")
	errBadPayloadCRC   = errors.New("wal: payload CRC mismatch")
	errHeaderTruncated = errors.New("wal: truncated frame header")
	errFrameTooLarge   = errors.New("wal: framed record exceeds recovery limit")
)

type superblock struct {
	SlotSeq  uint64
	Cycle    uint64
	NextSeq  uint64
	Capacity uint64
	Flags    uint64
}

type frameHeader struct {
	Flags      byte
	Cycle      uint64
	Seq        uint64
	PayloadLen uint32
}

func encodeSuperblock(sb *superblock) []byte {
	buf := make([]byte, superblockSize)
	buf[0] = sbMagic0
	buf[1] = sbMagic1
	buf[2] = sbMagic2
	buf[3] = sbMagic3
	buf[4] = sbMagic4
	buf[5] = sbMagic5
	buf[6] = sbMagic6
	buf[7] = sbMagic7
	binary.LittleEndian.PutUint32(buf[8:12], superblockVersion)
	binary.LittleEndian.PutUint32(buf[12:16], 0)
	binary.LittleEndian.PutUint64(buf[16:24], sb.SlotSeq)
	binary.LittleEndian.PutUint64(buf[24:32], sb.Cycle)
	binary.LittleEndian.PutUint64(buf[32:40], sb.NextSeq)
	binary.LittleEndian.PutUint64(buf[40:48], sb.Capacity)
	binary.LittleEndian.PutUint64(buf[48:56], sb.Flags)
	binary.LittleEndian.PutUint32(buf[56:60], crc32.ChecksumIEEE(buf[:56]))
	return buf
}

func decodeSuperblock(buf []byte) (*superblock, error) {
	if len(buf) < superblockSize {
		return nil, errors.New("wal: truncated superblock")
	}
	if buf[0] != sbMagic0 || buf[1] != sbMagic1 || buf[2] != sbMagic2 || buf[3] != sbMagic3 ||
		buf[4] != sbMagic4 || buf[5] != sbMagic5 || buf[6] != sbMagic6 || buf[7] != sbMagic7 {
		return nil, errors.New("wal: invalid superblock magic")
	}
	if binary.LittleEndian.Uint32(buf[8:12]) != superblockVersion {
		return nil, errors.New("wal: unsupported superblock version")
	}
	wantCRC := binary.LittleEndian.Uint32(buf[56:60])
	if crc32.ChecksumIEEE(buf[:56]) != wantCRC {
		return nil, errors.New("wal: superblock CRC mismatch")
	}
	return &superblock{
		SlotSeq:  binary.LittleEndian.Uint64(buf[16:24]),
		Cycle:    binary.LittleEndian.Uint64(buf[24:32]),
		NextSeq:  binary.LittleEndian.Uint64(buf[32:40]),
		Capacity: binary.LittleEndian.Uint64(buf[40:48]),
		Flags:    binary.LittleEndian.Uint64(buf[48:56]),
	}, nil
}

func encodeFrame(buf []byte, cycle, seq uint64, flags byte, payload []byte) int {
	payloadLen := uint32(len(payload))
	binary.LittleEndian.PutUint32(buf[0:4], frameMagic)
	buf[4] = frameVersion
	buf[5] = flags
	binary.LittleEndian.PutUint16(buf[6:8], headerSize)
	binary.LittleEndian.PutUint64(buf[8:16], cycle)
	binary.LittleEndian.PutUint64(buf[16:24], seq)
	binary.LittleEndian.PutUint32(buf[24:28], payloadLen)
	binary.LittleEndian.PutUint32(buf[28:32], crc32.ChecksumIEEE(buf[:28]))
	copy(buf[headerSize:headerSize+len(payload)], payload)
	trailer := headerSize + len(payload)
	binary.LittleEndian.PutUint32(buf[trailer:trailer+crcSize], crc32.ChecksumIEEE(payload))
	return trailer + crcSize
}

func decodeFrameHeader(buf []byte, maxPayload int) (frameHeader, error) {
	if len(buf) < headerSize {
		return frameHeader{}, errHeaderTruncated
	}
	if binary.LittleEndian.Uint32(buf[0:4]) != frameMagic {
		return frameHeader{}, errBadMagic
	}
	if buf[4] != frameVersion {
		return frameHeader{}, errBadVersion
	}
	if binary.LittleEndian.Uint16(buf[6:8]) != headerSize {
		return frameHeader{}, errBadHeaderSize
	}
	wantHeaderCRC := binary.LittleEndian.Uint32(buf[28:32])
	if crc32.ChecksumIEEE(buf[:28]) != wantHeaderCRC {
		return frameHeader{}, errBadHeaderCRC
	}
	payloadLen := binary.LittleEndian.Uint32(buf[24:28])
	if int(payloadLen) > maxPayload {
		return frameHeader{}, errFrameTooLarge
	}
	return frameHeader{
		Flags:      buf[5],
		Cycle:      binary.LittleEndian.Uint64(buf[8:16]),
		Seq:        binary.LittleEndian.Uint64(buf[16:24]),
		PayloadLen: payloadLen,
	}, nil
}

func frameLength(payloadLen uint32) int64 {
	return headerSize + int64(payloadLen) + crcSize
}
