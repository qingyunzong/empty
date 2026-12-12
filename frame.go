package tsrange

import (
	"encoding/binary"
	"fmt"
	"hash/crc64"
)

const (
	magicSize       = 4
	headerSize      = 40
	crcSize         = 8
	headerCRCOffset = 32
	headerCRCLength = 8
	frameVersion    = uint16(1)

	offsetMagic      = 0
	offsetVersion    = 4
	offsetFlags      = 6
	offsetHeaderLen  = 8
	offsetReserved   = 10
	offsetPayloadLen = 12
	offsetSequence   = 16
	offsetTimestamp  = 24
	offsetHeaderCRC  = headerCRCOffset
)

var frameMagic = [magicSize]byte{'T', 'S', 'R', '1'}

var crcTable = crc64.MakeTable(crc64.ECMA)

func frameLength(payloadLength int) int {
	return headerSize + payloadLength + crcSize
}

func encodeFrame(destination []byte, sequence uint64, record Record) error {
	payloadLength := recordEncodedSize(record)
	if payloadLength > maxPayloadSize {
		return fmt.Errorf("%w: payload length %d exceeds %d", ErrInvalidRecord, payloadLength, maxPayloadSize)
	}

	totalLength := frameLength(payloadLength)
	if len(destination) < totalLength {
		return fmt.Errorf("%w: frame buffer has %d bytes, need %d", ErrInvalidRecord, len(destination), totalLength)
	}
	frame := destination[:totalLength]

	copy(frame[offsetMagic:offsetMagic+magicSize], frameMagic[:])
	binary.BigEndian.PutUint16(frame[offsetVersion:offsetVersion+2], frameVersion)
	binary.BigEndian.PutUint16(frame[offsetFlags:offsetFlags+2], 0)
	binary.BigEndian.PutUint16(frame[offsetHeaderLen:offsetHeaderLen+2], headerSize)
	binary.BigEndian.PutUint16(frame[offsetReserved:offsetReserved+2], 0)
	binary.BigEndian.PutUint32(frame[offsetPayloadLen:offsetPayloadLen+4], uint32(payloadLength))
	binary.BigEndian.PutUint64(frame[offsetSequence:offsetSequence+8], sequence)
	binary.BigEndian.PutUint64(frame[offsetTimestamp:offsetTimestamp+8], uint64(record.Timestamp))

	headerCRC := crc64.Checksum(frame[:headerCRCOffset], crcTable)
	binary.BigEndian.PutUint64(frame[offsetHeaderCRC:offsetHeaderCRC+headerCRCLength], headerCRC)

	payloadStart := headerSize
	payloadEnd := payloadStart + payloadLength
	if err := encodeRecord(frame[payloadStart:payloadEnd], record); err != nil {
		return err
	}

	frameCRC := crc64.Update(0, crcTable, frame[:payloadEnd])
	binary.BigEndian.PutUint64(frame[payloadEnd:payloadEnd+crcSize], frameCRC)
	return nil
}

type frameHeader struct {
	PayloadLength int
	Sequence      uint64
	Timestamp     int64
}

func parseFrameHeader(header []byte) (frameHeader, error) {
	if len(header) < headerSize {
		return frameHeader{}, fmt.Errorf("%w: short header %d bytes", ErrCorruptFrame, len(header))
	}
	if string(header[offsetMagic:offsetMagic+magicSize]) != string(frameMagic[:]) {
		return frameHeader{}, fmt.Errorf("%w: bad magic", ErrCorruptFrame)
	}
	if binary.BigEndian.Uint16(header[offsetVersion:offsetVersion+2]) != frameVersion {
		return frameHeader{}, fmt.Errorf("%w: unsupported version", ErrCorruptFrame)
	}
	if binary.BigEndian.Uint16(header[offsetHeaderLen:offsetHeaderLen+2]) != headerSize {
		return frameHeader{}, fmt.Errorf("%w: unsupported header length", ErrCorruptFrame)
	}

	payloadLength := int(binary.BigEndian.Uint32(header[offsetPayloadLen : offsetPayloadLen+4]))
	if payloadLength < minPayloadSize || payloadLength > maxPayloadSize {
		return frameHeader{}, fmt.Errorf("%w: invalid payload length %d", ErrCorruptFrame, payloadLength)
	}

	return frameHeader{
		PayloadLength: payloadLength,
		Sequence:      binary.BigEndian.Uint64(header[offsetSequence : offsetSequence+8]),
		Timestamp:     int64(binary.BigEndian.Uint64(header[offsetTimestamp : offsetTimestamp+8])),
	}, nil
}

func verifyHeaderChecksum(header []byte) error {
	expectedHeaderCRC := crc64.Checksum(header[:headerCRCOffset], crcTable)
	actualHeaderCRC := binary.BigEndian.Uint64(header[offsetHeaderCRC : offsetHeaderCRC+headerCRCLength])
	if expectedHeaderCRC != actualHeaderCRC {
		return fmt.Errorf("%w: header checksum mismatch", ErrCorruptFrame)
	}
	return nil
}

func verifyFrameChecksum(header, payload, footer []byte) error {
	expected := crc64.Update(crc64.Update(0, crcTable, header), crcTable, payload)
	actual := binary.BigEndian.Uint64(footer)
	if expected != actual {
		return fmt.Errorf("%w: frame checksum mismatch", ErrCorruptFrame)
	}
	return nil
}
