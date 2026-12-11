package compilecache

import (
	"encoding/binary"
	"hash/crc32"
	"io"
	"os"
)

const (
	walMagic        = "CCWL"
	walVersion byte = 1
	// 4 magic + 1 version + 1 kind + 2 reserved + 8 sequence + 4 length.
	walHeaderSize  = 20
	walCRCFullSize = 4
)

const (
	kindPut        byte = 1
	kindInvalidate byte = 2
	kindDelete     byte = 3
)

type decoder struct {
	data []byte
	pos  int
}

func (d *decoder) byteValue() (byte, error) {
	if d.pos >= len(d.data) {
		return 0, io.ErrUnexpectedEOF
	}
	value := d.data[d.pos]
	d.pos++
	return value, nil
}

func (d *decoder) uint32() (uint32, error) {
	if d.pos+4 > len(d.data) {
		return 0, io.ErrUnexpectedEOF
	}
	value := binary.BigEndian.Uint32(d.data[d.pos:])
	d.pos += 4
	return value, nil
}

func (d *decoder) uint64() (uint64, error) {
	if d.pos+8 > len(d.data) {
		return 0, io.ErrUnexpectedEOF
	}
	value := binary.BigEndian.Uint64(d.data[d.pos:])
	d.pos += 8
	return value, nil
}

func (d *decoder) bytesValue() ([]byte, error) {
	length, err := d.uint32()
	if err != nil {
		return nil, err
	}
	if uint64(length) > uint64(len(d.data)-d.pos) {
		return nil, io.ErrUnexpectedEOF
	}
	value := d.data[d.pos : d.pos+int(length)]
	d.pos += int(length)
	return value, nil
}

func (d *decoder) stringValue() (string, error) {
	value, err := d.bytesValue()
	return string(value), err
}

func (d *decoder) keyValue() (Key, error) {
	value, err := d.stringValue()
	if err != nil {
		return "", err
	}
	key := Key(value)
	if !key.Valid() {
		return "", ErrWALCorrupt
	}
	return key, nil
}

func appendString(buffer []byte, value string) []byte {
	buffer = binary.BigEndian.AppendUint32(buffer, uint32(len(value)))
	return append(buffer, value...)
}

func appendBytes(buffer []byte, value []byte) []byte {
	buffer = binary.BigEndian.AppendUint32(buffer, uint32(len(value)))
	return append(buffer, value...)
}

func appendKey(buffer []byte, key Key) []byte {
	return appendString(buffer, string(key))
}

func encodeEntryPayload(entry *Entry) []byte {
	size := 1 +
		4 + len(entry.Key) +
		4 + len(entry.Index.Artifact) +
		4 + len(entry.Index.Digest) +
		8 +
		4 + len(entry.Index.Data) +
		4 +
		0
	for _, dependency := range entry.Dependencies {
		size += 4 + len(dependency)
	}

	return appendEntryPayload(make([]byte, 0, size), entry)
}

func appendEntryPayload(buffer []byte, entry *Entry) []byte {
	dependencyCount := len(entry.Dependencies)
	buffer = append(buffer, walVersion)
	buffer = appendKey(buffer, entry.Key)
	buffer = appendString(buffer, entry.Index.Artifact)
	buffer = appendString(buffer, entry.Index.Digest)
	buffer = binary.BigEndian.AppendUint64(buffer, uint64(entry.Index.Size))
	buffer = appendBytes(buffer, entry.Index.Data)
	buffer = binary.BigEndian.AppendUint32(buffer, uint32(dependencyCount))
	for _, dependency := range entry.Dependencies {
		buffer = appendKey(buffer, dependency)
	}
	return buffer
}

func decodeEntryPayload(payload []byte) (Entry, error) {
	reader := decoder{data: payload}
	version, err := reader.byteValue()
	if err != nil {
		return Entry{}, err
	}
	if version != walVersion {
		return Entry{}, ErrWALCorrupt
	}

	var entry Entry
	if entry.Key, err = reader.keyValue(); err != nil {
		return Entry{}, err
	}
	if entry.Index.Artifact, err = reader.stringValue(); err != nil {
		return Entry{}, err
	}
	if entry.Index.Digest, err = reader.stringValue(); err != nil {
		return Entry{}, err
	}
	size, err := reader.uint64()
	if err != nil {
		return Entry{}, err
	}
	entry.Index.Size = int64(size)
	if entry.Index.Data, err = reader.bytesValue(); err != nil {
		return Entry{}, err
	}
	dependencyCount, err := reader.uint32()
	if err != nil {
		return Entry{}, err
	}
	if dependencyCount > 1_000_000 || uint64(dependencyCount) > uint64(len(payload)) {
		return Entry{}, ErrWALCorrupt
	}
	entry.Dependencies = make([]Key, 0, dependencyCount)
	for index := uint32(0); index < dependencyCount; index++ {
		dependency, err := reader.keyValue()
		if err != nil {
			return Entry{}, err
		}
		entry.Dependencies = append(entry.Dependencies, dependency)
	}
	if reader.pos != len(payload) {
		return Entry{}, ErrWALCorrupt
	}
	return entry, nil
}

func encodeRootPayload(root Key) []byte {
	buffer := make([]byte, 0, 1+4+len(root))
	buffer = append(buffer, walVersion)
	return appendKey(buffer, root)
}

func decodeRootPayload(payload []byte) (Key, error) {
	reader := decoder{data: payload}
	version, err := reader.byteValue()
	if err != nil {
		return "", err
	}
	if version != walVersion {
		return "", ErrWALCorrupt
	}
	root, err := reader.keyValue()
	if err != nil {
		return "", err
	}
	if reader.pos != len(payload) {
		return "", ErrWALCorrupt
	}
	return root, nil
}

func buildFrame(kind byte, sequence uint64, payload []byte) []byte {
	buffer := make([]byte, 0, walHeaderSize+len(payload)+walCRCFullSize)
	frameStart := len(buffer)
	buffer = append(buffer, walMagic...)
	buffer = append(buffer, walVersion, kind, 0, 0)
	buffer = binary.BigEndian.AppendUint64(buffer, sequence)
	buffer = binary.BigEndian.AppendUint32(buffer, uint32(len(payload)))
	buffer = append(buffer, payload...)
	checksum := crc32.ChecksumIEEE(buffer[frameStart:])
	buffer = binary.BigEndian.AppendUint32(buffer, checksum)
	return buffer
}

func writeAll(file *os.File, buffer []byte) error {
	for len(buffer) > 0 {
		n, err := file.Write(buffer)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		if n > len(buffer) {
			return io.ErrShortWrite
		}
		buffer = buffer[n:]
	}
	return nil
}

type walFile struct {
	path       string
	file       *os.File
	syncWrites bool
	bytes      int64
}

func openWAL(path string, syncWrites bool) (*walFile, error) {
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o600)
	if err != nil {
		return nil, err
	}
	info, err := file.Stat()
	if err != nil {
		_ = file.Close()
		return nil, err
	}
	return &walFile{path: path, file: file, syncWrites: syncWrites, bytes: info.Size()}, nil
}

func (wal *walFile) append(kind byte, sequence uint64, payload []byte) error {
	frame := buildFrame(kind, sequence, payload)
	return wal.writeFrame(frame)
}

func (wal *walFile) writeFrame(frame []byte) error {
	if err := writeAll(wal.file, frame); err != nil {
		return err
	}
	wal.bytes += int64(len(frame))
	if wal.syncWrites {
		return wal.file.Sync()
	}
	return nil
}

func (wal *walFile) truncate(size int64) error {
	if err := wal.file.Truncate(size); err != nil {
		return err
	}
	wal.bytes = size
	return nil
}

func (wal *walFile) sync() error { return wal.file.Sync() }

func (wal *walFile) close() error { return wal.file.Close() }
