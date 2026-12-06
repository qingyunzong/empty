package diskbuffer

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"io"
)

const (
	// DataFilePrefix is the required prefix for segmented data files.
	DataFilePrefix = "buffer-data-"
	// DataFileSuffix is the suffix for segmented data files.
	DataFileSuffix = ".dat"

	// LedgerPagePrefix and LedgerPageSuffix identify the two ledger pages.
	LedgerPagePrefix = "buffer-ledger-"
	LedgerPageSuffix = ".ledger"

	// RecordHeaderSize is the fixed binary record header length in bytes.
	RecordHeaderSize = 32
	// TailPayloadSize is the fixed payload length of a segment tail marker.
	TailPayloadSize = 32
	// TailFrameSize is the complete tail-marker frame length.
	TailFrameSize = RecordHeaderSize + TailPayloadSize

	ledgerHeaderSize = 32
	recordVersion    = uint16(1)

	// FlagTail marks a record frame as a segment-end truncation marker.
	FlagTail uint32 = 1 << 0
)

var (
	// RecordMagic identifies ordinary event records.
	RecordMagic = [4]byte{'D', 'B', 'R', 'R'}
	// TailMagic identifies a clean segment tail/truncation marker.
	TailMagic = [4]byte{'D', 'B', 'R', 'T'}

	ledgerMagic = [8]byte{'G', 'S', 'D', 'L', 'G', 'R', '0', '1'}
	crc32CTable = crc32.MakeTable(crc32.Castagnoli)
)

var (
	// ErrShortFrame means a frame could not be read completely.
	ErrShortFrame = errors.New("diskbuffer: short frame")
	// ErrBadFrameHeader means a frame header has an unsupported magic/length/version.
	ErrBadFrameHeader = errors.New("diskbuffer: invalid record header")
	// ErrHeaderCRC means the record header CRC32C does not match.
	ErrHeaderCRC = errors.New("diskbuffer: record header CRC32C mismatch")
	// ErrPayloadCRC means the record payload CRC32C does not match.
	ErrPayloadCRC = errors.New("diskbuffer: record payload CRC32C mismatch")
)

type frameHeader struct {
	Magic        [4]byte
	HeaderLength uint16
	Version      uint16
	RecordID     uint64
	PayloadLen   uint32
	Flags        uint32
	HeaderCRC    uint32
	PayloadCRC   uint32
}

func dataFilePath(dir string, fileID uint64) string {
	return dir + "/" + DataFilePrefix + uint64ToString(fileID) + DataFileSuffix
}

func ledgerPagePath(dir string, slot int) string {
	return dir + "/" + LedgerPagePrefix + uint64ToString(uint64(slot)) + LedgerPageSuffix
}

func parseDataFileID(name string) (uint64, bool) {
	const prefixLen = len(DataFilePrefix)
	const suffixLen = len(DataFileSuffix)
	if len(name) <= prefixLen+suffixLen || !hasPrefix(name, DataFilePrefix) || !hasSuffix(name, DataFileSuffix) {
		return 0, false
	}
	digits := name[prefixLen : len(name)-suffixLen]
	if digits == "" {
		return 0, false
	}
	var id uint64
	for _, ch := range digits {
		if ch < '0' || ch > '9' {
			return 0, false
		}
		id = id*10 + uint64(ch-'0')
	}
	return id, true
}

func hasPrefix(s, prefix string) bool {
	return len(s) >= len(prefix) && s[:len(prefix)] == prefix
}

func hasSuffix(s, suffix string) bool {
	return len(s) >= len(suffix) && s[len(s)-len(suffix):] == suffix
}

func uint64ToString(value uint64) string {
	if value == 0 {
		return "0"
	}
	var buf [20]byte
	i := len(buf)
	for value > 0 {
		i--
		buf[i] = byte('0' + value%10)
		value /= 10
	}
	return string(buf[i:])
}

func checksumCRC32C(data []byte) uint32 {
	return crc32.Checksum(data, crc32CTable)
}

func encodeFrame(magic [4]byte, recordID uint64, payload []byte, flags uint32) []byte {
	frame := make([]byte, RecordHeaderSize+len(payload))
	copy(frame[0:4], magic[:])
	binary.BigEndian.PutUint16(frame[4:6], RecordHeaderSize)
	binary.BigEndian.PutUint16(frame[6:8], recordVersion)
	binary.BigEndian.PutUint64(frame[8:16], recordID)
	binary.BigEndian.PutUint32(frame[16:20], uint32(len(payload)))
	binary.BigEndian.PutUint32(frame[20:24], flags)
	binary.BigEndian.PutUint32(frame[24:28], checksumCRC32C(frame[:24]))
	binary.BigEndian.PutUint32(frame[28:32], checksumCRC32C(payload))
	copy(frame[RecordHeaderSize:], payload)
	return frame
}

func encodeRecordFrame(recordID uint64, payload []byte) []byte {
	return encodeFrame(RecordMagic, recordID, payload, 0)
}

func encodeTailFrame(fileID, lastRecordID, recordCount, dataBytes uint64) []byte {
	payload := make([]byte, TailPayloadSize)
	binary.BigEndian.PutUint64(payload[0:8], fileID)
	binary.BigEndian.PutUint64(payload[8:16], lastRecordID)
	binary.BigEndian.PutUint64(payload[16:24], recordCount)
	binary.BigEndian.PutUint64(payload[24:32], dataBytes)
	return encodeFrame(TailMagic, lastRecordID, payload, FlagTail)
}

func decodeFrameHeader(buf []byte) (frameHeader, error) {
	var header frameHeader
	if len(buf) < RecordHeaderSize {
		return header, ErrShortFrame
	}
	copy(header.Magic[:], buf[0:4])
	header.HeaderLength = binary.BigEndian.Uint16(buf[4:6])
	header.Version = binary.BigEndian.Uint16(buf[6:8])
	header.RecordID = binary.BigEndian.Uint64(buf[8:16])
	header.PayloadLen = binary.BigEndian.Uint32(buf[16:20])
	header.Flags = binary.BigEndian.Uint32(buf[20:24])
	header.HeaderCRC = binary.BigEndian.Uint32(buf[24:28])
	header.PayloadCRC = binary.BigEndian.Uint32(buf[28:32])

	if header.HeaderLength != RecordHeaderSize || header.Version != recordVersion {
		return header, ErrBadFrameHeader
	}
	if header.Magic != RecordMagic && header.Magic != TailMagic {
		return header, ErrBadFrameHeader
	}
	if checksumCRC32C(buf[:24]) != header.HeaderCRC {
		return header, ErrHeaderCRC
	}
	return header, nil
}

func verifyPayloadCRC(payload []byte, expected uint32) error {
	if checksumCRC32C(payload) != expected {
		return ErrPayloadCRC
	}
	return nil
}

func writeFull(writer io.Writer, payload []byte) error {
	for len(payload) > 0 {
		n, err := writer.Write(payload)
		if err != nil {
			return err
		}
		if n == 0 {
			return io.ErrShortWrite
		}
		payload = payload[n:]
	}
	return nil
}

func syncDirectory(dir string) error {
	directory, err := openDirectory(dir)
	if err != nil {
		return err
	}
	defer directory.Close()
	return directory.Sync()
}
