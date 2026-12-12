package tsrange

import (
	"encoding/binary"
	"fmt"
	"math"
)

const (
	timestampSize    = 8
	entityLengthSize = 2
	valueSize        = 8
	minPayloadSize   = timestampSize + entityLengthSize + valueSize
	maxEntityLength  = 1<<16 - 1
	maxPayloadSize   = minPayloadSize + maxEntityLength
)

// Record is one time-series point. Timestamp is an int64 Unix-like monotonic
// value in the caller's chosen unit; EntityID identifies the metric entity.
type Record struct {
	Timestamp int64
	EntityID  string
	Value     float64
}

func recordEncodedSize(record Record) int {
	return minPayloadSize + len(record.EntityID)
}

func validateRecord(record Record) error {
	if len(record.EntityID) > maxEntityLength {
		return fmt.Errorf("%w: entity id length %d exceeds %d", ErrInvalidRecord, len(record.EntityID), maxEntityLength)
	}
	return nil
}

func encodeRecord(destination []byte, record Record) error {
	payloadLength := recordEncodedSize(record)
	if len(destination) < payloadLength {
		return fmt.Errorf("%w: destination has %d bytes, need %d", ErrInvalidRecord, len(destination), payloadLength)
	}

	binary.BigEndian.PutUint64(destination[0:timestampSize], uint64(record.Timestamp))
	binary.BigEndian.PutUint16(destination[timestampSize:timestampSize+entityLengthSize], uint16(len(record.EntityID)))
	entityOffset := timestampSize + entityLengthSize
	copy(destination[entityOffset:entityOffset+len(record.EntityID)], record.EntityID)
	valueOffset := entityOffset + len(record.EntityID)
	binary.BigEndian.PutUint64(destination[valueOffset:valueOffset+valueSize], math.Float64bits(record.Value))
	return nil
}

func decodeRecord(payload []byte) (Record, error) {
	if len(payload) < minPayloadSize {
		return Record{}, fmt.Errorf("%w: payload length %d is below %d", ErrCorruptFrame, len(payload), minPayloadSize)
	}

	entityLength := int(binary.BigEndian.Uint16(payload[timestampSize : timestampSize+entityLengthSize]))
	payloadLength := minPayloadSize + entityLength
	if len(payload) < payloadLength {
		return Record{}, fmt.Errorf("%w: payload length %d requires %d", ErrCorruptFrame, len(payload), payloadLength)
	}

	entityOffset := timestampSize + entityLengthSize
	valueOffset := entityOffset + entityLength
	return Record{
		Timestamp: int64(binary.BigEndian.Uint64(payload[0:timestampSize])),
		EntityID:  string(payload[entityOffset:valueOffset]),
		Value:     math.Float64frombits(binary.BigEndian.Uint64(payload[valueOffset : valueOffset+valueSize])),
	}, nil
}
