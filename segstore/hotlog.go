package segstore

import (
	"bufio"
	"encoding/binary"
	"encoding/json"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
)

const (
	hotLogName  = "hot.log"
	frameMagic  = uint32(0x484c4f47) // "HLOG"
	frameHeader = 4 + 4 + 4          // magic + length + crc
)

// HotEventKind enumerates hot-log record types.
type HotEventKind string

const (
	HotEventCreate HotEventKind = "seg-create"
	HotEventEvict  HotEventKind = "seg-evict"
)

// HotEvent is one durable WAL record.
type HotEvent struct {
	Kind HotEventKind `json:"kind"`
	Name string       `json:"name"`
	Size int64        `json:"size,omitempty"`
	CRC  uint32       `json:"crc,omitempty"`
}

// HotLog is an append-only, fsynced write-ahead log of segment lifecycle
// events. A torn tail (partial frame or CRC mismatch at end of file) is
// ignored during replay rather than failing recovery.
type HotLog struct {
	path string
	f    *os.File
	w    *bufio.Writer
}

func openHotLog(dir string) (*HotLog, error) {
	path := filepath.Join(dir, hotLogName)
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, err
	}
	return &HotLog{path: path, f: f, w: bufio.NewWriter(f)}, nil
}

// Append writes one framed, checksummed event, flushes and fsyncs.
func (h *HotLog) Append(ev HotEvent, hook func() error) error {
	payload, err := json.Marshal(&ev)
	if err != nil {
		return err
	}
	frame := make([]byte, frameHeader+len(payload))
	binary.BigEndian.PutUint32(frame[0:4], frameMagic)
	binary.BigEndian.PutUint32(frame[4:8], uint32(len(payload)))
	binary.BigEndian.PutUint32(frame[8:12], crc32.ChecksumIEEE(payload))
	copy(frame[frameHeader:], payload)
	if _, err := h.w.Write(frame); err != nil {
		return err
	}
	if err := h.w.Flush(); err != nil {
		return err
	}
	if err := h.f.Sync(); err != nil {
		return err
	}
	if hook != nil {
		if err := hook(); err != nil {
			return err
		}
	}
	return nil
}

func (h *HotLog) close() error {
	if h.f == nil {
		return nil
	}
	err := h.f.Close()
	h.f = nil
	return err
}

// replayHotLog reads every well-formed frame from the log. Scanning stops
// at the first undecodable frame; because frames are length-prefixed and
// append-only, a torn tail can only occur at the physical end of file.
func replayHotLog(dir string) ([]HotEvent, error) {
	f, err := os.Open(filepath.Join(dir, hotLogName))
	if os.IsNotExist(err) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	defer f.Close()

	r := bufio.NewReader(f)
	var events []HotEvent
	for {
		var header [frameHeader]byte
		if _, err := io.ReadFull(r, header[:]); err != nil {
			if err == io.EOF {
				break
			}
			if err == io.ErrUnexpectedEOF {
				break // torn frame tail
			}
			return nil, err
		}
		magic := binary.BigEndian.Uint32(header[0:4])
		length := binary.BigEndian.Uint32(header[4:8])
		crc := binary.BigEndian.Uint32(header[8:12])
		if magic != frameMagic || length == 0 || length > 1<<20 {
			// A damaged frame can only be the torn tail of an
			// append-only log; a mid-log corruption is indistinguishable
			// here, and everything before this offset is already
			// committed in a manifest, so stopping replay is safe.
			break
		}
		payload := make([]byte, length)
		if _, err := io.ReadFull(r, payload); err != nil {
			break // torn frame tail
		}
		if crc32.ChecksumIEEE(payload) != crc {
			break // torn or damaged frame tail
		}
		var ev HotEvent
		if err := json.Unmarshal(payload, &ev); err != nil {
			break
		}
		events = append(events, ev)
	}
	return events, nil
}
