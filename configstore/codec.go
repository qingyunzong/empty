package configstore

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"sort"
	"time"
)

const (
	frameMagic           = "CFG1"
	frameHeaderSize      = 16
	maxPayloadSize       = 256 << 20
	kindBatch       byte = 1
	kindSnapshot    byte = 2
)

var (
	// ErrTornRecord indicates a WAL frame was cut off by a crash.
	ErrTornRecord = errors.New("configstore: torn WAL record")
	// ErrCorruptRecord indicates a WAL frame failed validation.
	ErrCorruptRecord = errors.New("configstore: corrupt WAL record")
)

type encodeBuffer struct {
	data []byte
}

func (b *encodeBuffer) byte(value byte) {
	b.data = append(b.data, value)
}

func (b *encodeBuffer) uint16(value uint16) {
	var encoded [2]byte
	binary.BigEndian.PutUint16(encoded[:], value)
	b.data = append(b.data, encoded[:]...)
}

func (b *encodeBuffer) uint32(value uint32) {
	var encoded [4]byte
	binary.BigEndian.PutUint32(encoded[:], value)
	b.data = append(b.data, encoded[:]...)
}

func (b *encodeBuffer) uint64(value uint64) {
	var encoded [8]byte
	binary.BigEndian.PutUint64(encoded[:], value)
	b.data = append(b.data, encoded[:]...)
}

func (b *encodeBuffer) int64(value int64) {
	b.uint64(uint64(value))
}

func (b *encodeBuffer) bytes(value []byte) {
	b.data = append(b.data, value...)
}

func encodeBatchPayload(version uint64, committedAt time.Time, changes []Change) ([]byte, error) {
	if uint64(len(changes)) > uint64(^uint32(0)) {
		return nil, fmt.Errorf("%w: too many changes", ErrInvalidPath)
	}
	var buffer encodeBuffer
	buffer.byte(kindBatch)
	buffer.uint64(version)
	buffer.int64(committedAt.UnixNano())
	buffer.uint32(uint32(len(changes)))
	for i, change := range changes {
		if len(change.Path) > maxPathBytes || len(change.Value) > maxPayloadSize {
			return nil, fmt.Errorf("change %d exceeds encoded size limit", i)
		}
		buffer.byte(byte(change.Type))
		buffer.uint32(uint32(len(change.Path)))
		buffer.bytes([]byte(change.Path))
		buffer.uint32(uint32(len(change.Value)))
		buffer.bytes(change.Value)
	}
	if len(buffer.data) > maxPayloadSize {
		return nil, fmt.Errorf("%w: batch payload too large", ErrCorruptRecord)
	}
	return buffer.data, nil
}

func encodeSnapshotPayload(version uint64, committedAt time.Time, root *Node) []byte {
	var buffer encodeBuffer
	buffer.byte(kindSnapshot)
	buffer.uint64(version)
	buffer.int64(committedAt.UnixNano())
	encodeNode(&buffer, root)
	return buffer.data
}

func encodeNode(buffer *encodeBuffer, node *Node) {
	if node == nil {
		buffer.byte(0)
		buffer.uint32(0)
		buffer.uint32(0)
		return
	}
	if node.hasValue {
		buffer.byte(1)
	} else {
		buffer.byte(0)
	}
	buffer.uint32(uint32(len(node.value)))
	buffer.bytes(node.value)

	names := make([]string, 0, len(node.children))
	for name := range node.children {
		names = append(names, name)
	}
	sort.Strings(names)
	buffer.uint32(uint32(len(names)))
	for _, name := range names {
		buffer.uint32(uint32(len(name)))
		buffer.bytes([]byte(name))
		encodeNode(buffer, node.children[name])
	}
}

func encodeFrame(payload []byte) []byte {
	frame := make([]byte, frameHeaderSize+len(payload))
	copy(frame[0:4], frameMagic)
	binary.BigEndian.PutUint32(frame[4:8], uint32(len(payload)))
	binary.BigEndian.PutUint32(frame[8:12], crc32.ChecksumIEEE(payload))
	headerCRC := crc32.ChecksumIEEE(frame[:12])
	binary.BigEndian.PutUint32(frame[12:16], headerCRC)
	copy(frame[frameHeaderSize:], payload)
	return frame
}

type decoder struct {
	data []byte
	pos  int
}

func (d *decoder) byteValue() (byte, error) {
	if d.pos+1 > len(d.data) {
		return 0, io.ErrUnexpectedEOF
	}
	value := d.data[d.pos]
	d.pos++
	return value, nil
}

func (d *decoder) uint32Value() (uint32, error) {
	if d.pos+4 > len(d.data) {
		return 0, io.ErrUnexpectedEOF
	}
	value := binary.BigEndian.Uint32(d.data[d.pos:])
	d.pos += 4
	return value, nil
}

func (d *decoder) uint64Value() (uint64, error) {
	if d.pos+8 > len(d.data) {
		return 0, io.ErrUnexpectedEOF
	}
	value := binary.BigEndian.Uint64(d.data[d.pos:])
	d.pos += 8
	return value, nil
}

func (d *decoder) take(length int) ([]byte, error) {
	if length < 0 || d.pos+length > len(d.data) {
		return nil, io.ErrUnexpectedEOF
	}
	value := d.data[d.pos : d.pos+length]
	d.pos += length
	return value, nil
}

// Record is one decoded WAL frame. Frame retains the original bytes for compaction.
type Record struct {
	Kind      byte
	Version   uint64
	Timestamp int64
	Changes   []Change
	Root      *Node
	Frame     []byte
}

func decodePayload(payload []byte) (*Record, error) {
	d := &decoder{data: payload}
	kind, err := d.byteValue()
	if err != nil {
		return nil, err
	}
	version, err := d.uint64Value()
	if err != nil {
		return nil, err
	}
	timestamp, err := d.uint64Value()
	if err != nil {
		return nil, err
	}
	record := &Record{Kind: kind, Version: version, Timestamp: int64(timestamp)}

	switch kind {
	case kindBatch:
		count, err := d.uint32Value()
		if err != nil {
			return nil, err
		}
		record.Changes = make([]Change, 0, count)
		for i := uint32(0); i < count; i++ {
			changeType, err := d.byteValue()
			if err != nil {
				return nil, err
			}
			pathLength, err := d.uint32Value()
			if err != nil {
				return nil, err
			}
			pathBytes, err := d.take(int(pathLength))
			if err != nil {
				return nil, err
			}
			valueLength, err := d.uint32Value()
			if err != nil {
				return nil, err
			}
			value, err := d.take(int(valueLength))
			if err != nil {
				return nil, err
			}
			change := Change{Path: string(pathBytes), Type: ChangeType(changeType)}
			if change.Type == ChangeSet {
				change.Value = value
			}
			record.Changes = append(record.Changes, change)
		}
	case kindSnapshot:
		root, err := decodeNode(d)
		if err != nil {
			return nil, err
		}
		record.Root = root
	default:
		return nil, fmt.Errorf("%w: unknown record kind %d", ErrCorruptRecord, kind)
	}

	if d.pos != len(d.data) {
		return nil, fmt.Errorf("%w: %d trailing payload bytes", ErrCorruptRecord, len(d.data)-d.pos)
	}
	return record, nil
}

func decodeNode(d *decoder) (*Node, error) {
	hasValue, err := d.byteValue()
	if err != nil {
		return nil, err
	}
	valueLength, err := d.uint32Value()
	if err != nil {
		return nil, err
	}
	value, err := d.take(int(valueLength))
	if err != nil {
		return nil, err
	}
	childCount, err := d.uint32Value()
	if err != nil {
		return nil, err
	}
	node := &Node{children: make(map[string]*Node, childCount)}
	if hasValue == 1 {
		node.hasValue = true
		node.value = value
	}
	for i := uint32(0); i < childCount; i++ {
		nameLength, err := d.uint32Value()
		if err != nil {
			return nil, err
		}
		nameBytes, err := d.take(int(nameLength))
		if err != nil {
			return nil, err
		}
		child, err := decodeNode(d)
		if err != nil {
			return nil, err
		}
		node.children[string(nameBytes)] = child
	}
	return node, nil
}

// readFrame reads one complete validated frame. It returns io.EOF only at a
// clean frame boundary.
func readFrame(reader io.Reader) (frame []byte, payload []byte, err error) {
	var header [frameHeaderSize]byte
	readHeader, err := io.ReadFull(reader, header[:])
	if err != nil {
		if errors.Is(err, io.EOF) && readHeader == 0 {
			return nil, nil, io.EOF
		}
		return nil, nil, fmt.Errorf("%w: truncated header: %v", ErrTornRecord, err)
	}

	if string(header[0:4]) != frameMagic {
		return nil, nil, fmt.Errorf("%w: bad magic", ErrCorruptRecord)
	}
	payloadLength := binary.BigEndian.Uint32(header[4:8])
	expectedPayloadCRC := binary.BigEndian.Uint32(header[8:12])
	expectedHeaderCRC := binary.BigEndian.Uint32(header[12:16])
	if crc32.ChecksumIEEE(header[:12]) != expectedHeaderCRC {
		return nil, nil, fmt.Errorf("%w: bad header crc", ErrCorruptRecord)
	}
	if payloadLength > maxPayloadSize {
		return nil, nil, fmt.Errorf("%w: payload length %d", ErrCorruptRecord, payloadLength)
	}

	frame = make([]byte, frameHeaderSize+int(payloadLength))
	copy(frame[:frameHeaderSize], header[:])
	payload = frame[frameHeaderSize:]
	if _, err := io.ReadFull(reader, payload); err != nil {
		return frame, nil, fmt.Errorf("%w: truncated payload: %v", ErrTornRecord, err)
	}
	if crc32.ChecksumIEEE(payload) != expectedPayloadCRC {
		return frame, nil, fmt.Errorf("%w: bad payload crc", ErrCorruptRecord)
	}
	return frame, payload, nil
}
